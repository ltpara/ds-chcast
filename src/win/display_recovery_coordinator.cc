#define NOMINMAX
#include "win/display_recovery_coordinator.h"
#include "win/display_recovery_semantics.h"
#include "win/display_uninstall_topology.h"
#include <bcrypt.h>
#include <sddl.h>
#include <algorithm>
#include <cstring>
#include <limits>

namespace chast {
namespace {
constexpr uint32_t kMagic = 0x314f4343; // CCO1
constexpr uint32_t kVersion = 1;
constexpr size_t kMaxString = 4096;
constexpr size_t kMaxReferenceBytes = 64 * 1024;

bool fail(std::string* error, const char* message) {
    if (error) *error = message;
    return false;
}

bool sha256(const uint8_t* data, size_t size, std::array<uint8_t, 32>& digest) {
    BCRYPT_ALG_HANDLE algorithm = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    DWORD object_size = 0, returned = 0;
    std::vector<uint8_t> object;
    bool ok = BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) >= 0 &&
        BCryptGetProperty(algorithm, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&object_size),
            sizeof(object_size), &returned, 0) >= 0 && returned == sizeof(object_size) && object_size;
    if (ok) {
        object.resize(object_size);
        ok = BCryptCreateHash(algorithm, &hash, object.data(), object_size, nullptr, 0, 0) >= 0 &&
            (size == 0 || BCryptHashData(hash, const_cast<PUCHAR>(data), static_cast<ULONG>(size), 0) >= 0) &&
            BCryptFinishHash(hash, digest.data(), static_cast<ULONG>(digest.size()), 0) >= 0;
    }
    if (hash) BCryptDestroyHash(hash);
    if (algorithm) BCryptCloseAlgorithmProvider(algorithm, 0);
    return ok;
}

struct Writer {
    std::vector<uint8_t> bytes;
    bool good = true;
    bool can_append(size_t size) const {
        return good && bytes.size() <= kDisplayRecoveryCoordinatorMaxDecisionBytes &&
            size <= kDisplayRecoveryCoordinatorMaxDecisionBytes - bytes.size();
    }
    void raw(const uint8_t* data, size_t size) {
        if ((size && !data) || !can_append(size)) { good = false; return; }
        if (size) bytes.insert(bytes.end(), data, data + size);
    }
    void u32(uint32_t value) {
        if (!can_append(4)) { good = false; return; }
        for (unsigned i = 0; i < 4; ++i) bytes.push_back(static_cast<uint8_t>(value >> (i * 8)));
    }
    void u64(uint64_t value) {
        if (!can_append(8)) { good = false; return; }
        for (unsigned i = 0; i < 8; ++i) bytes.push_back(static_cast<uint8_t>(value >> (i * 8)));
    }
    void blob(const uint8_t* data, size_t size) {
        if (size > UINT32_MAX || size > kDisplayRecoveryCoordinatorMaxDecisionBytes - 4 ||
            bytes.size() > kDisplayRecoveryCoordinatorMaxDecisionBytes - 4 - size || (size && !data)) {
            good = false; return;
        }
        u32(static_cast<uint32_t>(size));
        raw(data, size);
    }
    void text(std::string_view value) {
        if (value.size() > kMaxString) { good = false; return; }
        blob(reinterpret_cast<const uint8_t*>(value.data()), value.size());
    }
    void wide(std::wstring_view value) {
        if (!good || value.size() > kMaxString || bytes.size() > kDisplayRecoveryCoordinatorMaxDecisionBytes - 4 ||
            value.size() > (kDisplayRecoveryCoordinatorMaxDecisionBytes - bytes.size() - 4) / 2) {
            good = false; return;
        }
        u32(static_cast<uint32_t>(value.size()));
        for (size_t i = 0; i < value.size(); ++i) {
            const auto unit = static_cast<uint16_t>(value[i]);
            if (!unit) { good = false; return; }
            if (unit >= 0xd800 && unit <= 0xdbff) {
                if (i + 1 >= value.size()) { good = false; return; }
                const auto low = static_cast<uint16_t>(value[++i]);
                if (low < 0xdc00 || low > 0xdfff) { good = false; return; }
                bytes.push_back(static_cast<uint8_t>(unit));
                bytes.push_back(static_cast<uint8_t>(unit >> 8));
                bytes.push_back(static_cast<uint8_t>(low));
                bytes.push_back(static_cast<uint8_t>(low >> 8));
                continue;
            }
            if (unit >= 0xdc00 && unit <= 0xdfff) { good = false; return; }
            bytes.push_back(static_cast<uint8_t>(unit));
            bytes.push_back(static_cast<uint8_t>(unit >> 8));
        }
    }
};

struct Reader {
    const std::vector<uint8_t>& bytes;
    size_t at = 0;
    bool good = true;
    bool take(size_t count, const uint8_t*& data) {
        if (!good || at > bytes.size() || count > bytes.size() - at) { good = false; return false; }
        data = bytes.data() + at;
        at += count;
        return true;
    }
    uint32_t u32() {
        const uint8_t* data = nullptr;
        if (!take(4, data)) return 0;
        return uint32_t(data[0]) | (uint32_t(data[1]) << 8) |
            (uint32_t(data[2]) << 16) | (uint32_t(data[3]) << 24);
    }
    uint64_t u64() {
        const uint8_t* data = nullptr;
        if (!take(8, data)) return 0;
        uint64_t value = 0;
        for (unsigned i = 0; i < 8; ++i) value |= uint64_t(data[i]) << (i * 8);
        return value;
    }
    bool blob(std::vector<uint8_t>& value, size_t limit) {
        const uint32_t size = u32();
        if (!good || size > limit) { good = false; return false; }
        const uint8_t* data = nullptr;
        if (!take(size, data)) return false;
        value.assign(data, data + size);
        return true;
    }
    bool text(std::string& value) {
        std::vector<uint8_t> data;
        if (!blob(data, kMaxString) || std::find(data.begin(), data.end(), 0) != data.end()) return false;
        value.assign(data.begin(), data.end());
        return true;
    }
    bool wide(std::wstring& value) {
        const uint32_t count = u32();
        if (!good || at > bytes.size() || count > kMaxString || count > (bytes.size() - at) / 2) { good = false; return false; }
        value.clear();
        value.reserve(count);
        for (uint32_t i = 0; i < count; ++i) {
            const uint16_t unit = static_cast<uint16_t>(bytes[at]) |
                (static_cast<uint16_t>(bytes[at + 1]) << 8);
            at += 2;
            if (!unit || (unit >= 0xdc00 && unit <= 0xdfff)) { good = false; return false; }
            if (unit >= 0xd800 && unit <= 0xdbff) {
                if (i + 1 >= count) { good = false; return false; }
                const uint16_t low = static_cast<uint16_t>(bytes[at]) |
                    (static_cast<uint16_t>(bytes[at + 1]) << 8);
                if (low < 0xdc00 || low > 0xdfff) { good = false; return false; }
                at += 2;
                value.push_back(static_cast<wchar_t>(unit));
                value.push_back(static_cast<wchar_t>(low));
                ++i;
                continue;
            }
            value.push_back(static_cast<wchar_t>(unit));
        }
        return true;
    }
};

bool id32(std::string_view value) {
    return value.size() == 32 && std::all_of(value.begin(), value.end(), [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    });
}

bool valid_utc(std::string_view value) {
    if (value.size() != 20 || value[4] != '-' || value[7] != '-' || value[10] != 'T' ||
        value[13] != ':' || value[16] != ':' || value[19] != 'Z') return false;
    for (size_t i = 0; i < value.size(); ++i) {
        if (i == 4 || i == 7 || i == 10 || i == 13 || i == 16 || i == 19) continue;
        if (value[i] < '0' || value[i] > '9') return false;
    }
    return true;
}

bool valid_sid(const std::string& text) {
    if (text.empty() || text.size() > 184) return false;
    std::wstring wide(text.begin(), text.end());
    PSID sid = nullptr;
    if (!ConvertStringSidToSidW(wide.c_str(), &sid)) return false;
    LPWSTR normalized = nullptr;
    const bool converted = ConvertSidToStringSidW(sid, &normalized) != FALSE;
    const bool same = converted && _wcsicmp(wide.c_str(), normalized) == 0;
    if (normalized) LocalFree(normalized);
    LocalFree(sid);
    return same;
}

bool same_luid(LUID left, LUID right) {
    return left.LowPart == right.LowPart && left.HighPart == right.HighPart;
}

bool same_text(const std::wstring& left, const std::wstring& right) {
    return !left.empty() && !right.empty() && _wcsicmp(left.c_str(), right.c_str()) == 0;
}

void write_mode_value(Writer& writer, const PersistentModeSemanticValue& value) {
    writer.u32(value.fields); writer.u32(value.width); writer.u32(value.height);
    writer.u32(value.refresh_hz); writer.u32(value.bits_per_pixel);
    writer.u32(static_cast<uint32_t>(value.position_x));
    writer.u32(static_cast<uint32_t>(value.position_y));
    writer.u32(value.orientation); writer.u32(value.display_flags); writer.u32(value.fixed_output);
}

bool read_mode_value(Reader& reader, PersistentModeSemanticValue& value) {
    value.fields = reader.u32(); value.width = reader.u32(); value.height = reader.u32();
    value.refresh_hz = reader.u32(); value.bits_per_pixel = reader.u32();
    value.position_x = static_cast<LONG>(reader.u32());
    value.position_y = static_cast<LONG>(reader.u32());
    value.orientation = reader.u32(); value.display_flags = reader.u32(); value.fixed_output = reader.u32();
    return reader.good;
}

void write_mode_target(Writer& writer, const DisplayRecoveryCoordinatorModeTarget& target) {
    writer.u32(target.output_index); writer.u32(target.plane);
    writer.wide(target.monitor_interface); writer.wide(target.monitor_instance);
    writer.u32(static_cast<uint32_t>(target.target_adapter.LowPart));
    writer.u32(static_cast<uint32_t>(target.target_adapter.HighPart));
    writer.u32(target.target_id); write_mode_value(writer, target.value);
}

bool read_mode_target(Reader& reader, DisplayRecoveryCoordinatorModeTarget& target) {
    target.output_index = reader.u32(); target.plane = reader.u32();
    if (!reader.wide(target.monitor_interface) || !reader.wide(target.monitor_instance)) return false;
    target.target_adapter.LowPart = static_cast<LONG>(reader.u32());
    target.target_adapter.HighPart = static_cast<LONG>(reader.u32());
    target.target_id = reader.u32();
    return read_mode_value(reader, target.value);
}

bool write_source(Writer& writer, const DisplayRecoveryCoordinatorSource& source, std::string* error) {
    writer.u32(static_cast<uint32_t>(source.binding.recovery.identity.kind));
    writer.u32(static_cast<uint32_t>(source.disposition));
    writer.text(source.binding.operation_id);
    writer.text(source.binding.authorization.decision_id);
    writer.text(source.binding.authorization.actor_sid);
    writer.text(source.binding.authorization.acknowledged_at);
    writer.u64(source.binding.compensation_sequence);
    std::vector<uint8_t> reference;
    if (!encode_display_recovery_reference(source.binding.recovery, reference, error) || reference.size() > kMaxReferenceBytes) return false;
    writer.blob(reference.data(), reference.size());
    writer.u32(source.output_index); writer.wide(source.monitor_interface); writer.wide(source.monitor_instance);
    writer.u32(static_cast<uint32_t>(source.target_adapter.LowPart));
    writer.u32(static_cast<uint32_t>(source.target_adapter.HighPart));
    writer.u32(source.target_id);
    return writer.good;
}

bool read_source(Reader& reader, DisplayRecoveryCoordinatorSource& source, std::string* error) {
    const uint32_t kind = reader.u32();
    if (!reader.good || (kind != static_cast<uint32_t>(DisplayRecoveryKind::Topology) &&
        kind != static_cast<uint32_t>(DisplayRecoveryKind::PersistentMode))) return false;
    source.disposition = static_cast<DisplayRecoveryCoordinatorDisposition>(reader.u32());
    source.binding.recovery.identity.kind = static_cast<DisplayRecoveryKind>(kind);
    if (!reader.text(source.binding.operation_id) ||
        !reader.text(source.binding.authorization.decision_id) ||
        !reader.text(source.binding.authorization.actor_sid) ||
        !reader.text(source.binding.authorization.acknowledged_at)) return false;
    source.binding.compensation_sequence = reader.u64();
    std::vector<uint8_t> reference;
    if (!reader.blob(reference, kMaxReferenceBytes) ||
        !decode_display_recovery_reference(reference, source.binding.recovery, error) ||
        source.binding.recovery.identity.kind != static_cast<DisplayRecoveryKind>(kind)) return false;
    source.output_index = reader.u32();
    if (!reader.wide(source.monitor_interface) || !reader.wide(source.monitor_instance)) return false;
    source.target_adapter.LowPart = static_cast<LONG>(reader.u32());
    source.target_adapter.HighPart = static_cast<LONG>(reader.u32());
    source.target_id = reader.u32();
    return reader.good;
}

bool encode_target(const DisplayRecoveryCoordinatorPlan& plan, std::vector<uint8_t>& bytes, std::string* error) {
    Writer writer;
    writer.blob(plan.target_layout.data(), plan.target_layout.size());
    writer.u32(static_cast<uint32_t>(plan.mode_targets.size()));
    for (const auto& target : plan.mode_targets) write_mode_target(writer, target);
    if (!writer.good) return fail(error, "CCO1 target exceeds its bounded canonical encoding");
    bytes = std::move(writer.bytes);
    return true;
}

bool canonical_mode_value(uint32_t plane, const PersistentModeSemanticValue& value) {
    if (plane > 1) return false;
    PersistentDisplayModeSemantics probe;
    probe.device = L"CCO1 validation";
    probe.monitor = L"CCO1 validation";
    probe.original[plane] = value;
    probe.wanted[plane] = value;
    return assess_persistent_mode_plane_observation(probe, plane, value) ==
        PersistentModePlaneObservationClass::MatchesOriginalAndWanted;
}

bool target_layout_and_modes_valid(const DisplayRecoveryCoordinatorPlan& plan,
    DisplayUninstallTopology& layout, std::string* error) {
    std::vector<uint8_t> canonical;
    if (plan.target_layout.empty() || plan.target_layout.size() > kDisplayRecoveryCoordinatorMaxDecisionBytes ||
        !decode_display_uninstall_topology(plan.target_layout, layout, error) ||
        !layout.desktop.has_boot_id ||
        !encode_display_uninstall_topology(layout, canonical, error) || canonical != plan.target_layout)
        return fail(error, "CCO1 final layout must be a canonical boot-bound CUT2/CUT3 topology");
    if (plan.mode_targets.size() > kDisplayRecoveryCoordinatorMaxModeTargets)
        return fail(error, "CCO1 contains too many per-output mode targets");
    uint32_t prior_output = 0, prior_plane = 0;
    bool first = true;
    for (const auto& target : plan.mode_targets) {
        if (target.output_index >= layout.layout.paths.size() || target.plane > 1 ||
            target.output_index >= layout.interfaces.size() || target.output_index >= layout.instances.size() ||
            !same_text(target.monitor_interface, layout.interfaces[target.output_index]) ||
            !same_text(target.monitor_instance, layout.instances[target.output_index]) ||
            !same_luid(target.target_adapter, layout.layout.paths[target.output_index].targetInfo.adapterId) ||
            target.target_id != layout.layout.paths[target.output_index].targetInfo.id)
            return fail(error, "CCO1 mode target identity does not match one exact layout output");
        if (!canonical_mode_value(target.plane, target.value))
            return fail(error, "CCO1 mode target contains an invalid semantic plane value");
        if (!first && (target.output_index < prior_output ||
            (target.output_index == prior_output && target.plane <= prior_plane)))
            return fail(error, "CCO1 mode targets are not in canonical output/plane order");
        first = false; prior_output = target.output_index; prior_plane = target.plane;
        if (target.plane == 0) {
            DisplayRecoveryOutputMapping mapping;
            mapping.classification = DisplayRecoveryOutputMappingClass::UniqueBaselineMatch;
            mapping.uninstall_output_index = target.output_index;
            mapping.monitor_instance = target.monitor_instance;
            mapping.target_adapter = target.target_adapter;
            mapping.target_id = target.target_id;
            PersistentDisplayModeSemantics mode;
            mode.device = target.monitor_instance;
            mode.monitor = target.monitor_interface;
            mode.adapter = target.target_adapter;
            mode.original[0] = target.value;
            const auto compatible = assess_persistent_runtime_mode_compatibility(mode, layout, mapping,
                target.monitor_interface, layout.layout.paths[target.output_index], layout.layout.modes);
            if (compatible.classification != DisplayRecoveryModeCompatibilityClass::Compatible)
                return fail(error, "CCO1 runtime mode target conflicts with its selected final CCD layout");
        }
    }
    return true;
}

bool validate_sources(const DisplayRecoveryCoordinatorPlan& plan, const DisplayUninstallTopology& layout,
    std::string* error) {
    if (plan.sources.empty() || plan.sources.size() > kDisplayRecoveryCoordinatorMaxSources)
        return fail(error, "CCO1 must disposition every selected source journal within its source limit");
    std::vector<bool> mapped_mode_outputs(layout.layout.paths.size(), false);
    for (size_t i = 0; i < plan.sources.size(); ++i) {
        const auto& source = plan.sources[i];
        const auto kind = source.binding.recovery.identity.kind;
        const auto& reference = source.binding.recovery;
        if (source.binding.operation_id != plan.operation_id ||
            source.binding.authorization.decision_id != plan.source_decision_id ||
            !valid_sid(source.binding.authorization.actor_sid) ||
            !valid_utc(source.binding.authorization.acknowledged_at) ||
            !source.binding.compensation_sequence || reference.identity.transaction_id.empty() ||
            (kind != DisplayRecoveryKind::Topology && kind != DisplayRecoveryKind::PersistentMode) ||
            reference.identity.kind != kind || !reference.identity.context.has_boot_id ||
            (source.disposition != DisplayRecoveryCoordinatorDisposition::RestoreToSelectedTarget &&
             source.disposition != DisplayRecoveryCoordinatorDisposition::PreserveObservedValue))
            return fail(error, "CCO1 source binding, disposition, or original authorization is incomplete");
        for (size_t j = 0; j < i; ++j) {
            const auto& prior = plan.sources[j].binding.recovery.identity;
            if (prior.kind == kind && prior.transaction_id == reference.identity.transaction_id)
                return fail(error, "CCO1 lists one source transaction more than once");
        }
        if (kind == DisplayRecoveryKind::PersistentMode) {
            if (source.output_index >= layout.layout.paths.size() || mapped_mode_outputs[source.output_index] ||
                source.output_index >= layout.interfaces.size() || source.output_index >= layout.instances.size() ||
                !same_text(source.monitor_interface, layout.interfaces[source.output_index]) ||
                !same_text(source.monitor_instance, layout.instances[source.output_index]) ||
                !same_luid(source.target_adapter, layout.layout.paths[source.output_index].targetInfo.adapterId) ||
                source.target_id != layout.layout.paths[source.output_index].targetInfo.id)
                return fail(error, "CCO1 CPM1 source does not map uniquely to its selected final output");
            mapped_mode_outputs[source.output_index] = true;
            for (uint32_t plane = 0; plane != 2; ++plane) {
                const auto matches = std::count_if(plan.mode_targets.begin(), plan.mode_targets.end(), [&](const auto& target) {
                    return target.output_index == source.output_index && target.plane == plane &&
                        same_text(target.monitor_interface, source.monitor_interface) &&
                        same_text(target.monitor_instance, source.monitor_instance) &&
                        same_luid(target.target_adapter, source.target_adapter) && target.target_id == source.target_id;
                });
                if (matches != 1) return fail(error, "CCO1 must select runtime and saved targets for every CPM1 source");
            }
        } else if (kind == DisplayRecoveryKind::Topology) {
            if (source.output_index != UINT32_MAX || !source.monitor_interface.empty() ||
                !source.monitor_instance.empty() || source.target_adapter.LowPart ||
                source.target_adapter.HighPart || source.target_id)
                return fail(error, "CCO1 topology disposition contains an unexpected per-output binding");
        } else {
            return fail(error, "CCO1 source kind is unknown");
        }
    }
    for (const auto& target : plan.mode_targets)
        if (!mapped_mode_outputs[target.output_index])
            return fail(error, "CCO1 contains a mode target without a selected CDB1-bound CPM1 source");
    return true;
}

bool validate_actions(const DisplayRecoveryCoordinatorPlan& plan, std::string* error) {
    if (plan.actions.empty() || plan.actions.size() > kDisplayRecoveryCoordinatorMaxActions)
        return fail(error, "CCO1 requires a bounded, non-empty action/verification DAG");
    const size_t action_count = plan.actions.size();
    std::vector<uint32_t> mode_verify(plan.mode_targets.size()), mode_restore(plan.mode_targets.size());
    std::vector<uint32_t> source_layout_verify(plan.sources.size());
    uint32_t global_layout_verify = 0, global_layout_restore = 0;
    uint32_t adapters_action = 0, recreate_action = 0;
    std::vector<std::vector<bool>> ancestors(action_count + 1,
        std::vector<bool>(action_count + 1, false));
    for (size_t i = 0; i < plan.actions.size(); ++i) {
        const auto& action = plan.actions[i];
        if (action.id != i + 1 || action.target_sha256 != plan.target_sha256)
            return fail(error, "CCO1 action identity/order or target hash is invalid");
        if (action.predecessors.size() > action_count)
            return fail(error, "CCO1 DAG edge count exceeds its action count");
        for (size_t p = 0; p < action.predecessors.size(); ++p) {
            const uint32_t predecessor = action.predecessors[p];
            if (!predecessor || predecessor >= action.id || (p && predecessor <= action.predecessors[p - 1]))
                return fail(error, "CCO1 DAG is cyclic, unordered, or contains duplicate dependencies");
            ancestors[action.id][predecessor] = true;
            for (size_t prior = 1; prior < action.id; ++prior)
                ancestors[action.id][prior] = ancestors[action.id][prior] || ancestors[predecessor][prior];
        }
        const bool mode_action = action.kind == DisplayRecoveryCoordinatorActionKind::RestoreRuntimeMode ||
            action.kind == DisplayRecoveryCoordinatorActionKind::RestoreSavedMode ||
            action.kind == DisplayRecoveryCoordinatorActionKind::VerifyRuntimeMode ||
            action.kind == DisplayRecoveryCoordinatorActionKind::VerifySavedMode;
        if (mode_action) {
            if (action.source_index >= plan.sources.size() || action.mode_target_index >= plan.mode_targets.size())
                return fail(error, "CCO1 mode action has no bound source or target");
            const auto& source = plan.sources[action.source_index];
            const auto& target = plan.mode_targets[action.mode_target_index];
            const uint32_t expected_plane = action.kind == DisplayRecoveryCoordinatorActionKind::RestoreRuntimeMode ||
                action.kind == DisplayRecoveryCoordinatorActionKind::VerifyRuntimeMode ? 0u : 1u;
            if (source.binding.recovery.identity.kind != DisplayRecoveryKind::PersistentMode ||
                source.output_index != target.output_index || target.plane != expected_plane)
                return fail(error, "CCO1 mode action does not match its CPM1 source and plane");
            const bool restore = action.kind == DisplayRecoveryCoordinatorActionKind::RestoreRuntimeMode ||
                action.kind == DisplayRecoveryCoordinatorActionKind::RestoreSavedMode;
            const bool verify = !restore;
            if (restore) {
                if (mode_restore[action.mode_target_index])
                    return fail(error, "CCO1 duplicates a mode-plane restore action");
                mode_restore[action.mode_target_index] = action.id;
            }
            if (verify) {
                if (mode_verify[action.mode_target_index])
                    return fail(error, "CCO1 duplicates a mode verification action");
                mode_verify[action.mode_target_index] = action.id;
            }
        } else {
            if (action.mode_target_index != UINT32_MAX) return fail(error, "CCO1 layout action unexpectedly names one mode target");
            switch (action.kind) {
            case DisplayRecoveryCoordinatorActionKind::EnsureOriginalAdapters:
                if (action.source_index != UINT32_MAX || adapters_action)
                    return fail(error, "CCO1 adapter restoration action is duplicated or source-bound");
                adapters_action = action.id;
                continue;
            case DisplayRecoveryCoordinatorActionKind::RecreateExactOutputs:
                if (action.source_index != UINT32_MAX || recreate_action)
                    return fail(error, "CCO1 output recreation action is duplicated or source-bound");
                recreate_action = action.id;
                continue;
            case DisplayRecoveryCoordinatorActionKind::RestoreLayout:
                if (action.source_index != UINT32_MAX || global_layout_restore)
                    return fail(error, "CCO1 layout restore action is duplicated or source-bound");
                global_layout_restore = action.id;
                continue;
            case DisplayRecoveryCoordinatorActionKind::VerifyLayout:
                break;
            default: return fail(error, "CCO1 action kind is unknown");
            }
            if (action.source_index != UINT32_MAX) {
                if (action.source_index >= plan.sources.size() ||
                    plan.sources[action.source_index].binding.recovery.identity.kind != DisplayRecoveryKind::Topology ||
                    plan.sources[action.source_index].disposition != DisplayRecoveryCoordinatorDisposition::PreserveObservedValue)
                    return fail(error, "CCO1 source-bound layout verification is not a preserved topology transaction");
                if (source_layout_verify[action.source_index])
                    return fail(error, "CCO1 duplicates a source-bound layout verification");
                source_layout_verify[action.source_index] = action.id;
            } else {
                if (global_layout_verify)
                    return fail(error, "CCO1 duplicates final layout verification");
                global_layout_verify = action.id;
            }
        }
    }
    // CCO1 v1 has no evidence format that proves cross-output side-effect
    // independence. Keep execution order serial until such proof is added.
    for (size_t id = 2; id <= action_count; ++id)
        if (!ancestors[id][id - 1])
            return fail(error, "CCO1 v1 requires a serial action order without proven independence");
    if (!global_layout_verify) return fail(error, "CCO1 DAG omits final layout verification");

    bool topology_restore = false, topology_preserve = false;
    for (size_t i = 0; i < plan.sources.size(); ++i) {
        if (plan.sources[i].binding.recovery.identity.kind != DisplayRecoveryKind::Topology) continue;
        if (plan.sources[i].disposition == DisplayRecoveryCoordinatorDisposition::RestoreToSelectedTarget)
            topology_restore = true;
        else {
            topology_preserve = true;
            if (!source_layout_verify[i])
                return fail(error, "CCO1 omits verification for a preserved topology source");
        }
    }
    if (topology_restore && topology_preserve)
        return fail(error, "CCO1 cannot mix whole-layout restore and preserve dispositions");
    if (topology_restore && !global_layout_restore)
        return fail(error, "CCO1 restore disposition omits the selected whole-layout action");
    if (topology_preserve && global_layout_restore)
        return fail(error, "CCO1 preserve disposition cannot include a whole-layout write");

    for (size_t i = 0; i < plan.mode_targets.size(); ++i) {
        if (!mode_verify[i]) return fail(error, "CCO1 DAG omits verification of a selected mode plane");
        const auto& source = plan.sources[std::find_if(plan.sources.begin(), plan.sources.end(), [&](const auto& value) {
            return value.binding.recovery.identity.kind == DisplayRecoveryKind::PersistentMode &&
                value.output_index == plan.mode_targets[i].output_index;
        }) - plan.sources.begin()];
        const bool should_restore = source.disposition == DisplayRecoveryCoordinatorDisposition::RestoreToSelectedTarget;
        if (should_restore != (mode_restore[i] != 0))
            return fail(error, "CCO1 mode-plane actions do not match their source disposition");
        if (mode_restore[i] && !ancestors[mode_verify[i]][mode_restore[i]])
            return fail(error, "CCO1 mode verification does not depend on its restore action");
        if (mode_restore[i]) {
            for (const auto prerequisite : {adapters_action, recreate_action, global_layout_restore})
                if (prerequisite && !ancestors[mode_restore[i]][prerequisite])
                    return fail(error, "CCO1 mode restoration must follow required adapter, output and layout actions");
        }
    }
    for (size_t source_index = 0; source_index < plan.sources.size(); ++source_index) {
        const auto& source = plan.sources[source_index];
        if (source.binding.recovery.identity.kind != DisplayRecoveryKind::PersistentMode ||
            source.disposition != DisplayRecoveryCoordinatorDisposition::RestoreToSelectedTarget)
            continue;
        size_t runtime_target = SIZE_MAX, saved_target = SIZE_MAX;
        for (size_t target_index = 0; target_index < plan.mode_targets.size(); ++target_index) {
            const auto& target = plan.mode_targets[target_index];
            if (target.output_index != source.output_index) continue;
            if (target.plane == 0) runtime_target = target_index;
            if (target.plane == 1) saved_target = target_index;
        }
        if (runtime_target == SIZE_MAX || saved_target == SIZE_MAX ||
            !mode_restore[runtime_target] || !mode_restore[saved_target] ||
            !mode_verify[saved_target] ||
            !ancestors[mode_restore[runtime_target]][mode_restore[saved_target]] ||
            !ancestors[mode_restore[runtime_target]][mode_verify[saved_target]])
            return fail(error, "CCO1 runtime mode restoration must follow saved-mode restoration and verification");
    }
    if (adapters_action && recreate_action && !ancestors[recreate_action][adapters_action])
        return fail(error, "CCO1 output recreation must depend on adapter restoration");
    if (adapters_action && global_layout_restore && !ancestors[global_layout_restore][adapters_action])
        return fail(error, "CCO1 layout restoration must depend on adapter restoration");
    if (recreate_action && global_layout_restore && !ancestors[global_layout_restore][recreate_action])
        return fail(error, "CCO1 layout restoration must depend on exact output recreation");
    if (global_layout_verify != action_count)
        return fail(error, "CCO1 final layout verification must be the last serialized action");
    for (size_t source_index = 0; source_index < source_layout_verify.size(); ++source_index) {
        const auto verify_id = source_layout_verify[source_index];
        if (!verify_id) continue;
        for (const auto action_id : mode_restore)
            if (action_id && !ancestors[verify_id][action_id])
                return fail(error, "CCO1 preserved topology verification must follow all mode writes");
        for (const auto action_id : mode_verify)
            if (action_id && !ancestors[verify_id][action_id])
                return fail(error, "CCO1 preserved topology verification must follow all mode checks");
    }
    return true;
}

bool encode_without_checksum(const DisplayRecoveryCoordinatorPlan& plan, std::vector<uint8_t>& bytes,
    std::string* error) {
    Writer writer;
    writer.u32(kMagic); writer.u32(kVersion);
    writer.text(plan.operation_id); writer.text(plan.source_decision_id); writer.text(plan.decision_id);
    writer.text(plan.claimed_administrator_sid); writer.text(plan.claimed_approved_at_utc);
    writer.blob(plan.target_layout.data(), plan.target_layout.size());
    writer.u32(static_cast<uint32_t>(plan.mode_targets.size()));
    for (const auto& target : plan.mode_targets) write_mode_target(writer, target);
    writer.u32(static_cast<uint32_t>(plan.sources.size()));
    for (const auto& source : plan.sources)
        if (!write_source(writer, source, error)) return false;
    writer.u32(static_cast<uint32_t>(plan.actions.size()));
    for (const auto& action : plan.actions) {
        writer.u32(action.id); writer.u32(static_cast<uint32_t>(action.kind));
        writer.u32(action.source_index); writer.u32(action.mode_target_index);
        writer.u32(static_cast<uint32_t>(action.predecessors.size()));
        for (const auto dependency : action.predecessors) writer.u32(dependency);
        writer.raw(action.target_sha256.data(), action.target_sha256.size());
    }
    writer.raw(plan.target_sha256.data(), plan.target_sha256.size());
    if (!writer.good || writer.bytes.size() > kDisplayRecoveryCoordinatorMaxDecisionBytes - 32)
        return fail(error, "CCO1 decision exceeds its bounded encoding");
    bytes = std::move(writer.bytes);
    return true;
}
} // namespace

bool seal_display_recovery_coordinator_plan(DisplayRecoveryCoordinatorPlan& plan, std::string* error) {
    if (error) error->clear();
    auto candidate = plan;
    DisplayUninstallTopology layout;
    if (!id32(candidate.operation_id) || !id32(candidate.source_decision_id) || !id32(candidate.decision_id) ||
        candidate.decision_id == candidate.source_decision_id || !valid_sid(candidate.claimed_administrator_sid) ||
        !valid_utc(candidate.claimed_approved_at_utc))
        return fail(error, "CCO1 claimed metadata is malformed");
    if (!target_layout_and_modes_valid(candidate, layout, error) || !validate_sources(candidate, layout, error)) return false;
    std::vector<uint8_t> target;
    if (!encode_target(candidate, target, error) || !sha256(target.data(), target.size(), candidate.target_sha256))
        return fail(error, "cannot hash the CCO1 complete target");
    for (auto& action : candidate.actions) action.target_sha256 = candidate.target_sha256;
    if (!validate_display_recovery_coordinator_plan(candidate, error)) return false;
    plan = std::move(candidate);
    return true;
}

bool validate_display_recovery_coordinator_plan(const DisplayRecoveryCoordinatorPlan& plan, std::string* error) {
    if (error) error->clear();
    DisplayUninstallTopology layout;
    if (!id32(plan.operation_id) || !id32(plan.source_decision_id) || !id32(plan.decision_id) ||
        plan.decision_id == plan.source_decision_id || !valid_sid(plan.claimed_administrator_sid) ||
        !valid_utc(plan.claimed_approved_at_utc))
        return fail(error, "CCO1 claimed metadata is malformed");
    if (!target_layout_and_modes_valid(plan, layout, error) || !validate_sources(plan, layout, error)) return false;
    std::vector<uint8_t> target;
    std::array<uint8_t, 32> digest{};
    if (!encode_target(plan, target, error) || !sha256(target.data(), target.size(), digest) ||
        digest != plan.target_sha256)
        return fail(error, "CCO1 target hash does not match its complete target bytes");
    return validate_actions(plan, error);
}

bool encode_display_recovery_coordinator_plan(const DisplayRecoveryCoordinatorPlan& plan,
    std::vector<uint8_t>& bytes, std::string* error) {
    bytes.clear();
    if (error) error->clear();
    if (!validate_display_recovery_coordinator_plan(plan, error)) return false;
    if (!encode_without_checksum(plan, bytes, error)) return false;
    std::array<uint8_t, 32> digest{};
    if (!sha256(bytes.data(), bytes.size(), digest)) return fail(error, "cannot checksum the CCO1 decision");
    bytes.insert(bytes.end(), digest.begin(), digest.end());
    return true;
}

bool decode_display_recovery_coordinator_plan(const std::vector<uint8_t>& bytes,
    DisplayRecoveryCoordinatorPlan& plan, std::string* error) {
    plan = {};
    if (error) error->clear();
    if (bytes.size() < 8 + 32 || bytes.size() > kDisplayRecoveryCoordinatorMaxDecisionBytes)
        return fail(error, "CCO1 decision length is outside its bounds");
    std::array<uint8_t, 32> checksum{};
    if (!sha256(bytes.data(), bytes.size() - checksum.size(), checksum) ||
        !std::equal(checksum.begin(), checksum.end(), bytes.end() - checksum.size()))
        return fail(error, "CCO1 decision checksum is invalid");
    std::vector<uint8_t> body(bytes.begin(), bytes.end() - checksum.size());
    Reader reader{body};
    if (reader.u32() != kMagic || reader.u32() != kVersion ||
        !reader.text(plan.operation_id) || !reader.text(plan.source_decision_id) ||
        !reader.text(plan.decision_id) || !reader.text(plan.claimed_administrator_sid) ||
        !reader.text(plan.claimed_approved_at_utc) || !reader.blob(plan.target_layout, kDisplayRecoveryCoordinatorMaxDecisionBytes)) {
        plan = {};
        return fail(error, "CCO1 decision header or target is malformed");
    }
    uint32_t count = reader.u32();
    if (!reader.good || count > kDisplayRecoveryCoordinatorMaxModeTargets)
        return fail(error, "CCO1 mode-target count is invalid");
    plan.mode_targets.resize(count);
    for (auto& target : plan.mode_targets)
        if (!read_mode_target(reader, target)) { plan = {}; return fail(error, "CCO1 mode target is malformed"); }
    count = reader.u32();
    if (!reader.good || !count || count > kDisplayRecoveryCoordinatorMaxSources)
        return fail(error, "CCO1 source count is invalid");
    plan.sources.resize(count);
    for (auto& source : plan.sources)
        if (!read_source(reader, source, error)) { plan = {}; return fail(error, "CCO1 source binding is malformed"); }
    count = reader.u32();
    if (!reader.good || !count || count > kDisplayRecoveryCoordinatorMaxActions)
        return fail(error, "CCO1 action count is invalid");
    plan.actions.resize(count);
    for (auto& action : plan.actions) {
        action.id = reader.u32();
        action.kind = static_cast<DisplayRecoveryCoordinatorActionKind>(reader.u32());
        action.source_index = reader.u32(); action.mode_target_index = reader.u32();
        const uint32_t dependencies = reader.u32();
        if (!reader.good || dependencies > kDisplayRecoveryCoordinatorMaxActions) { plan = {}; return fail(error, "CCO1 DAG edge count is invalid"); }
        action.predecessors.resize(dependencies);
        for (auto& predecessor : action.predecessors) predecessor = reader.u32();
        const uint8_t* hash = nullptr;
        if (!reader.take(action.target_sha256.size(), hash)) { plan = {}; return fail(error, "CCO1 action target binding is truncated"); }
        std::copy(hash, hash + action.target_sha256.size(), action.target_sha256.begin());
    }
    const uint8_t* target_hash = nullptr;
    if (!reader.take(plan.target_sha256.size(), target_hash) || !reader.good || reader.at != body.size()) {
        plan = {}; return fail(error, "CCO1 decision has trailing or truncated data");
    }
    std::copy(target_hash, target_hash + plan.target_sha256.size(), plan.target_sha256.begin());
    if (!validate_display_recovery_coordinator_plan(plan, error)) { plan = {}; return false; }
    std::vector<uint8_t> canonical;
    if (!encode_display_recovery_coordinator_plan(plan, canonical, error) || canonical != bytes) {
        plan = {}; return fail(error, "CCO1 decision is valid but not canonically encoded");
    }
    return true;
}

} // namespace chast
