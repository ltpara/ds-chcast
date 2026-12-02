// CDB1 is exercised only against this test process's private journals.
#include "win/display_change_lease.h"
namespace {
// Keep the fixture's prefix/layout byte-compatible with the private DPM1
// writer; the production decoder below the reservation must accept it.
struct ReservationModeFixtureDiskRecord {
    struct Snapshot {
        wchar_t device[256]{};
        wchar_t monitor[512]{};
        LUID adapter{};
        DEVMODEW original[2]{};
        DEVMODEW wanted[2]{};
    };
    uint32_t magic = 0x314d5044;
    uint32_t version = 1;
    Snapshot snapshot{};
    LONG phase = 3, retained = 0, outcome = 0, skipped = 0, restored = 0;
};
DEVMODEW reservation_mode_fixture_mode(DWORD width, DWORD height, LONG x) {
    DEVMODEW value{};
    value.dmSize = sizeof(value);
    value.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY | DM_BITSPERPEL |
        DM_POSITION | DM_DISPLAYORIENTATION | DM_DISPLAYFLAGS | DM_DISPLAYFIXEDOUTPUT;
    value.dmPelsWidth = width; value.dmPelsHeight = height;
    value.dmDisplayFrequency = 60; value.dmBitsPerPel = 32;
    value.dmPosition.x = x; value.dmDisplayOrientation = DMDO_DEFAULT;
    value.dmDisplayFlags = 0; value.dmDisplayFixedOutput = DMDFO_DEFAULT;
    return value;
}
ReservationModeFixtureDiskRecord reservation_mode_fixture_record() {
    ReservationModeFixtureDiskRecord record{};
    std::copy_n(L"memory-display", 15, record.snapshot.device);
    const std::wstring monitor = L"\\\\?\\display#virtual";
    std::copy(monitor.begin(), monitor.end(), record.snapshot.monitor);
    record.snapshot.adapter = {10, 0};
    record.snapshot.original[0] = reservation_mode_fixture_mode(1920, 1080, 0);
    record.snapshot.original[1] = reservation_mode_fixture_mode(1600, 900, -1600);
    record.snapshot.wanted[0] = reservation_mode_fixture_mode(2560, 1440, 0);
    record.snapshot.wanted[1] = reservation_mode_fixture_mode(1280, 720, -1600);
    return record;
}
struct ReservationModeBackendState {
    chast::PersistentModeIdentity identity{L"\\\\?\\display#virtual", {10, 0}};
    DEVMODEW runtime = reservation_mode_fixture_mode(2560, 1440, 0);
    DEVMODEW saved = reservation_mode_fixture_mode(1600, 900, -1600);
    bool fail_saved_query = false;
    LONG changes = 0;
};
enum class ReservationTopologyFixtureKind { Cvd6, Cvd6NoModeOutput, Cvd6BadIdentity, Cvd6Pending, Cvd5 };
struct ReservationTopologyFixturePacked {
    UINT paths = 0, modes = 0;
    DISPLAYCONFIG_PATH_INFO path[64]{};
    DISPLAYCONFIG_MODE_INFO mode[256]{};
    wchar_t monitor[64][128]{};
};
struct ReservationTopologyFixtureVersion {
    ReservationTopologyFixturePacked expected{}, pending{};
    UINT has_pending = 0;
    LONG output_delta = 0;
    UINT changed = 0, allow_changes = 0;
};
struct ReservationTopologyFixtureRecovery {
    uint32_t magic = 0x43564436;
    UINT attachment = 0;
    ReservationTopologyFixturePacked original{};
    ReservationTopologyFixtureVersion versions[2]{};
    volatile LONG selected = 0, outcome = 0, retained = 0;
};
std::vector<uint8_t> reservation_topology_fixture_payload(
    const std::vector<uint8_t>& baseline_bytes, ReservationTopologyFixtureKind kind) {
    chast::DisplayUninstallTopology baseline;
    require(chast::decode_display_uninstall_topology(baseline_bytes, baseline, nullptr),
        "decode the fixture CUT2 before constructing its paired CVD journal");
    ReservationTopologyFixtureRecovery recovery;
    if (kind == ReservationTopologyFixtureKind::Cvd5) recovery.magic = 0x43564435;
    const auto pack = [&](ReservationTopologyFixturePacked& packed, const std::vector<size_t>& outputs) {
        packed.paths = static_cast<UINT>(outputs.size());
        packed.modes = static_cast<UINT>(baseline.layout.modes.size());
        std::copy(baseline.layout.modes.begin(), baseline.layout.modes.end(), packed.mode);
        for (size_t i = 0; i < outputs.size(); ++i) {
            const size_t source = outputs[i];
            packed.path[i] = baseline.layout.paths[source];
            const auto& monitor_interface = baseline.interfaces[source];
            require(!monitor_interface.empty() && monitor_interface.size() < std::size(packed.monitor[i]),
                "fixture monitor interface fits the CVD6 wire field");
            std::copy(monitor_interface.begin(), monitor_interface.end(), packed.monitor[i]);
        }
    };
    std::vector<size_t> outputs(baseline.layout.paths.size());
    for (size_t i = 0; i < outputs.size(); ++i) outputs[i] = i;
    if (kind == ReservationTopologyFixtureKind::Cvd6NoModeOutput) outputs = {0};
    pack(recovery.original, outputs);
    pack(recovery.versions[0].expected, outputs);
    if (kind == ReservationTopologyFixtureKind::Cvd6BadIdentity) {
        auto& path = recovery.versions[0].expected.path[0];
        ++path.targetInfo.id;
        if (path.targetInfo.modeInfoIdx != DISPLAYCONFIG_PATH_MODE_IDX_INVALID)
            recovery.versions[0].expected.mode[path.targetInfo.modeInfoIdx].id = path.targetInfo.id;
    }
    if (kind == ReservationTopologyFixtureKind::Cvd6Pending) {
        recovery.versions[0].has_pending = 1;
        recovery.versions[0].pending = recovery.versions[0].expected;
        recovery.versions[0].output_delta = -1;
    }
    std::vector<uint8_t> bytes(sizeof(recovery));
    std::memcpy(bytes.data(), &recovery, sizeof(recovery));
    return bytes;
}
class ReservationModeBackend final : public chast::PersistentDisplayModeBackend {
public:
    explicit ReservationModeBackend(std::shared_ptr<ReservationModeBackendState> backend_state) : state_(backend_state) {}
    bool identity(const std::wstring&, chast::PersistentModeIdentity& result, std::string*) override {
        result = state_->identity;
        return true;
    }
    bool query(const std::wstring&, DWORD index, DEVMODEW& result, std::string* error) override {
        if (index == ENUM_CURRENT_SETTINGS) result = state_->runtime;
        else if (index == ENUM_REGISTRY_SETTINGS && !state_->fail_saved_query) result = state_->saved;
        else {
            if (error) *error = "fixture mode query failed";
            return false;
        }
        return true;
    }
    LONG change(const std::wstring&, const DEVMODEW& value, DWORD flags) override {
        ++state_->changes;
        const bool saved = (flags & CDS_UPDATEREGISTRY) != 0;
        require(flags == (saved ? DWORD(CDS_UPDATEREGISTRY | CDS_NORESET) : DWORD(0)) &&
            value.dmFields == (DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY | DM_BITSPERPEL),
            "coordinator mode backend receives only the exact plane and size/rate/depth request");
        auto& plane = saved ? state_->saved : state_->runtime;
        plane.dmPelsWidth = value.dmPelsWidth;
        plane.dmPelsHeight = value.dmPelsHeight;
        plane.dmDisplayFrequency = value.dmDisplayFrequency;
        plane.dmBitsPerPel = value.dmBitsPerPel;
        return DISP_CHANGE_SUCCESSFUL;
    }
private:
    std::shared_ptr<ReservationModeBackendState> state_;
};

struct CompensationBindingFixture {
    CompensationPreparationFixture prepared;
    Handle topology, persistent_mode;
    chast::DisplayRecoveryReference topology_reference, mode_reference;
    std::wstring topology_binding_path, mode_binding_path;
    explicit CompensationBindingFixture(unsigned index,
        ReservationTopologyFixtureKind topology_kind = ReservationTopologyFixtureKind::Cvd6)
        : prepared(index, "layout") {
        auto& source = prepared.source;
        require(source.authorize(source.operation), "create the original administrator decision for CDB1");
        const auto topology_path = chast::display_topology_store_path();
        topology.value = chast::create_identified_display_recovery_store(topology_path,
            chast::DisplayRecoveryKind::Topology, &source.error);
        const auto topology_payload = reservation_topology_fixture_payload(source.baseline.topology, topology_kind);
        require(topology.value != INVALID_HANDLE_VALUE &&
            chast::append_display_topology_record(topology.value, chast::DisplayTopologyRecordKind::Recovery,
                topology_payload.data(), topology_payload.size(), &source.error) &&
            chast::capture_display_recovery_reference(topology.value, topology_path,
                chast::DisplayRecoveryKind::Topology, topology_reference, &source.error),
            "create and capture an identified topology dependency in the fixture user directory");
        topology_binding_path = chast::compensation_binding_detail::path_for(source.operation,
            topology_reference.identity.transaction_id);

        const auto mode_path = chast::display_persistent_mode_store_path();
        persistent_mode.value = chast::create_identified_display_recovery_store(mode_path,
            chast::DisplayRecoveryKind::PersistentMode, &source.error);
        const auto mode_payload = reservation_mode_fixture_record();
        require(persistent_mode.value != INVALID_HANDLE_VALUE &&
            chast::append_display_topology_record(persistent_mode.value, chast::DisplayTopologyRecordKind::PersistentMode,
                &mode_payload, sizeof(mode_payload), &source.error) &&
            chast::capture_display_recovery_reference(persistent_mode.value, mode_path,
                chast::DisplayRecoveryKind::PersistentMode, mode_reference, &source.error),
            "create and capture an identified persistent-mode dependency in the fixture user directory");
        mode_binding_path = chast::compensation_binding_detail::path_for(source.operation,
            mode_reference.identity.transaction_id);
    }
    ~CompensationBindingFixture() {
        // These immutable CDB1 paths are derived from the fixture's random IDs.
        if (!topology_binding_path.empty()) DeleteFileW(topology_binding_path.c_str());
        if (!mode_binding_path.empty()) DeleteFileW(mode_binding_path.c_str());
        if (persistent_mode.value && persistent_mode.value != INVALID_HANDLE_VALUE) {
            CloseHandle(persistent_mode.value); persistent_mode.value = nullptr;
        }
        if (topology.value && topology.value != INVALID_HANDLE_VALUE) {
            CloseHandle(topology.value); topology.value = nullptr;
        }
        prepared.release_source();
    }
    std::string decision() const {
        chast::DisplayDriverCompensationState saved;
        require(chast::load_display_driver_compensation_store(prepared.source.compensation.value,
            prepared.source.lifecycle.value, saved, nullptr), "reload the fixture's durable CDC3 authorization");
        return saved.authorization.decision_id;
    }
};

void compensation_binding_tests() {
    unsigned count = 0;
    {
        CompensationBindingFixture f(3900 + ++count);
        auto& source = f.prepared.source;
        chast::DisplayDriverRecoveryBinding first, reopened;
        const auto decision = f.decision();
        const bool bound = chast::bind_display_driver_recovery_reference(source.lifecycle.value, source.compensation.value,
            f.topology.value, chast::DisplayRecoveryKind::Topology, source.operation, decision, first, &source.error);
        if (!bound) std::printf("CDB1 bind failed: %s\n", source.error.c_str());
        require(bound &&
            first.operation_id == source.operation && first.authorization.decision_id == decision &&
            first.recovery == f.topology_reference,
            "publish CDB1 only for the original operation, CDC3 decision and exact desktop prefix");
        require(chast::validate_display_driver_recovery_binding(source.lifecycle.value, source.compensation.value,
            f.topology.value, chast::DisplayRecoveryKind::Topology, source.operation, decision,
            f.topology_reference.identity.transaction_id, false, reopened, &source.error) && reopened.recovery == first.recovery,
            "reopen and verify the exact protected CDB1 binding");
        auto binding_bytes = [&] {
            Handle file;
            file.value = CreateFileW(f.topology_binding_path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
            require(file.value != INVALID_HANDLE_VALUE, "read only the fixture-owned CDB1 record");
            return journal_bytes(file.value);
        };
        const auto before_retry = binding_bytes();
        chast::DisplayDriverRecoveryBinding repeated;
        require(chast::bind_display_driver_recovery_reference(source.lifecycle.value, source.compensation.value,
            f.topology.value, chast::DisplayRecoveryKind::Topology, source.operation, decision, repeated, &source.error) &&
            repeated.recovery == first.recovery && binding_bytes() == before_retry,
            "repeated bind is idempotent and leaves the original record byte-for-byte unchanged");

        const uint32_t later = 0x544f5032;
        require(chast::append_display_topology_record(f.topology.value, chast::DisplayTopologyRecordKind::Growth,
            &later, sizeof(later), &source.error) && source.step(chast::DisplayDriverCompensationPhase::AdapterIntent, 0),
            "append only complete progress after both saved dependency prefixes");
        require(!chast::validate_display_driver_recovery_binding(source.lifecycle.value, source.compensation.value,
            f.topology.value, chast::DisplayRecoveryKind::Topology, source.operation, decision,
            f.topology_reference.identity.transaction_id, false, reopened, &source.error) &&
            chast::validate_display_driver_recovery_binding(source.lifecycle.value, source.compensation.value,
                f.topology.value, chast::DisplayRecoveryKind::Topology, source.operation, decision,
                f.topology_reference.identity.transaction_id, true, reopened, &source.error),
            "strict reopen rejects progress while explicit observation mode accepts intact append-only histories");
    }
    {
        CompensationBindingFixture f(3900 + ++count);
        auto& source = f.prepared.source;
        chast::DisplayDriverRecoveryBinding bound, out;
        const auto decision = f.decision();
        require(chast::bind_display_driver_recovery_reference(source.lifecycle.value, source.compensation.value,
            f.topology.value, chast::DisplayRecoveryKind::Topology, source.operation, decision, bound, &source.error),
            "create an isolated binding before negative identity checks");
        require(!chast::validate_display_driver_recovery_binding(source.lifecycle.value, source.compensation.value,
            f.topology.value, chast::DisplayRecoveryKind::Topology, std::string(32, 'f'), decision,
            f.topology_reference.identity.transaction_id, false, out, &source.error) && out.operation_id.empty(),
            "wrong operation cannot select or publish a stale binding result");
        require(!chast::validate_display_driver_recovery_binding(source.lifecycle.value, source.compensation.value,
            f.topology.value, chast::DisplayRecoveryKind::Topology, source.operation, std::string(32, 'f'),
            f.topology_reference.identity.transaction_id, false, out, &source.error) && out.operation_id.empty(),
            "wrong administrator decision is rejected");
        require(!chast::validate_display_driver_recovery_binding(source.lifecycle.value, source.compensation.value,
            f.topology.value, chast::DisplayRecoveryKind::PersistentMode, source.operation, decision,
            f.topology_reference.identity.transaction_id, true, out, &source.error) && out.operation_id.empty(),
            "wrong recovery kind cannot reinterpret a topology binding");

        Handle damaged;
        damaged.value = CreateFileW(f.topology_binding_path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ,
            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        LARGE_INTEGER size{}, tail{}; DWORD bytes = 0; BYTE last = 0;
        require(damaged.value != INVALID_HANDLE_VALUE && GetFileSizeEx(damaged.value, &size) && size.QuadPart > 0,
            "open only the fixture-created CDB1 for an integrity probe");
        tail.QuadPart = size.QuadPart - 1;
        require(SetFilePointerEx(damaged.value, tail, nullptr, FILE_BEGIN) && ReadFile(damaged.value, &last, 1, &bytes, nullptr) && bytes == 1,
            "read the fixture binding checksum tail");
        last ^= 1;
        require(SetFilePointerEx(damaged.value, tail, nullptr, FILE_BEGIN) && WriteFile(damaged.value, &last, 1, &bytes, nullptr) &&
            bytes == 1 && FlushFileBuffers(damaged.value), "damage only the fixture-owned binding checksum");
        CloseHandle(damaged.value); damaged.value = nullptr;
        require(!chast::validate_display_driver_recovery_binding(source.lifecycle.value, source.compensation.value,
            f.topology.value, chast::DisplayRecoveryKind::Topology, source.operation, decision,
            f.topology_reference.identity.transaction_id, true, out, &source.error),
            "damaged CDB1 remains blocking and grants no dependency observation");

        require(chast::bind_display_driver_recovery_reference(source.lifecycle.value, source.compensation.value,
            f.persistent_mode.value, chast::DisplayRecoveryKind::PersistentMode, source.operation, decision, bound, &source.error),
            "create a second valid binding for a distinct fixture recovery identity");
        require(MoveFileExW(f.mode_binding_path.c_str(), f.topology_binding_path.c_str(),
            MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH),
            "replace only the fixture topology binding with another valid CDB1 record");
        require(!chast::validate_display_driver_recovery_binding(source.lifecycle.value, source.compensation.value,
            f.topology.value, chast::DisplayRecoveryKind::Topology, source.operation, decision,
            f.topology_reference.identity.transaction_id, true, out, &source.error),
            "a valid binding copied from a different recovery transaction cannot be substituted");
    }
    {
        CompensationBindingFixture f(3900 + ++count);
        auto& source = f.prepared.source;
        const auto decision = f.decision();
        chast::DisplayDriverRecoveryBinding topology_bound, mode_bound;
        require(chast::bind_display_driver_recovery_reference(source.lifecycle.value, source.compensation.value,
            f.topology.value, chast::DisplayRecoveryKind::Topology, source.operation, decision, topology_bound, &source.error) &&
            chast::bind_display_driver_recovery_reference(source.lifecycle.value, source.compensation.value,
                f.persistent_mode.value, chast::DisplayRecoveryKind::PersistentMode, source.operation, decision, mode_bound, &source.error),
            "bind both identified active desktop records to this fixture operation without assigning an execution order");
        const auto topology_before = journal_bytes(f.topology.value);
        const auto mode_before = journal_bytes(f.persistent_mode.value);
        const auto lifecycle_before = journal_bytes(source.lifecycle.value);
        const auto compensation_before = journal_bytes(source.compensation.value);
        auto read_path = [](const std::wstring& path) {
            Handle file;
            file.value = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
            require(file.value != INVALID_HANDLE_VALUE, "open only a fixture-owned binding for byte-preservation verification");
            return journal_bytes(file.value);
        };
        const auto topology_binding_before = read_path(f.topology_binding_path);
        const auto mode_binding_before = read_path(f.mode_binding_path);
        const auto launches = custody_launch_attempts;
        f.prepared.release_source();
        CloseHandle(f.topology.value); f.topology.value = nullptr;
        CloseHandle(f.persistent_mode.value); f.persistent_mode.value = nullptr;
        session_readers.failure.clear();
        std::string error;
        chast::DisplayCompensationDesktopRetirement retired;
        const auto session = chast::DisplayDriverCompensationSession::prepare(source.operation, &error, &retired);
        require(!session && error.find("persistent mode recovery still requires its own evidence or action") != std::string::npos &&
            session_readers.pending == 0 && custody_launch_attempts == launches &&
            !retired.topology && !retired.persistent_mode,
            "two valid bindings cannot pass the terminal-only archive gate or invent an execution order");
        auto read_journal_path = [](const std::wstring& path) {
            Handle file;
            file.value = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
            require(file.value != INVALID_HANDLE_VALUE, "reopen only a fixture journal for byte-preservation verification");
            return journal_bytes(file.value);
        };
        require(read_journal_path(chast::display_topology_store_path()) == topology_before &&
            read_journal_path(chast::display_persistent_mode_store_path()) == mode_before &&
            read_journal_path(chast::display_driver_lifecycle_pending_path()) == lifecycle_before &&
            read_journal_path(chast::display_driver_compensation_pending_path()) == compensation_before &&
            read_journal_path(f.topology_binding_path) == topology_binding_before &&
            read_journal_path(f.mode_binding_path) == mode_binding_before,
            "unproven multi-transaction state leaves both dependencies, bindings and uninstall journals byte-for-byte intact");
        session_readers.failure.clear();
    }
    std::printf("desktop recovery binding scenarios: %u/%u PASS\n", count, count);
}

void bind_both_recovery_dependencies(CompensationBindingFixture& fixture) {
    auto& source = fixture.prepared.source;
    const auto decision = fixture.decision();
    chast::DisplayDriverRecoveryBinding topology, mode;
    require(chast::bind_display_driver_recovery_reference(source.lifecycle.value, source.compensation.value,
        fixture.topology.value, chast::DisplayRecoveryKind::Topology, source.operation, decision, topology, &source.error) &&
        chast::bind_display_driver_recovery_reference(source.lifecycle.value, source.compensation.value,
            fixture.persistent_mode.value, chast::DisplayRecoveryKind::PersistentMode,
            source.operation, decision, mode, &source.error),
        "bind both active desktop transactions to the exact uninstall operation and CDC3 decision");
}

void release_binding_fixture_handles(CompensationBindingFixture& fixture) {
    fixture.prepared.release_source();
    if (fixture.topology.value && fixture.topology.value != INVALID_HANDLE_VALUE) {
        CloseHandle(fixture.topology.value); fixture.topology.value = nullptr;
    }
    if (fixture.persistent_mode.value && fixture.persistent_mode.value != INVALID_HANDLE_VALUE) {
        CloseHandle(fixture.persistent_mode.value); fixture.persistent_mode.value = nullptr;
    }
}

void recovery_reservation_cross_mapping_tests() {
    unsigned count = 0;
    for (const auto scenario : {ReservationTopologyFixtureKind::Cvd6,
             ReservationTopologyFixtureKind::Cvd6NoModeOutput,
             ReservationTopologyFixtureKind::Cvd6Pending,
             ReservationTopologyFixtureKind::Cvd5,
             ReservationTopologyFixtureKind::Cvd6BadIdentity}) {
        CompensationBindingFixture fixture(4250 + ++count, scenario);
        auto& source = fixture.prepared.source;
        bind_both_recovery_dependencies(fixture);
        const std::vector<BYTE> topology_before = journal_bytes(fixture.topology.value);
        const std::vector<BYTE> mode_before = journal_bytes(fixture.persistent_mode.value);
        release_binding_fixture_handles(fixture);

        const chast::DisplayDriverRecoverySelection selection{
            fixture.topology_reference.identity.transaction_id,
            fixture.mode_reference.identity.transaction_id};
        auto reservation = chast::DisplayDriverRecoveryReservation::prepare(source.operation, selection, &source.error);
        require(reservation && reservation->dependencies().size() == 2,
            "reserve the exact selected CVD and CPM journals before cross-mapping");
        auto mode_state = std::make_shared<ReservationModeBackendState>();
        auto backend = std::make_shared<ReservationModeBackend>(mode_state);
        chast::DisplayDriverRecoveryPersistentModeObservation observation;
        observation.semantics.device = L"stale-result";
        const bool mapped = reservation->observe_selected_persistent_mode(observation, &source.error, backend);
        if (scenario == ReservationTopologyFixtureKind::Cvd6BadIdentity) {
            require(!mapped && observation.semantics.device.empty() && observation.topology_binding.operation_id.empty() &&
                observation.runtime_candidates.candidates.empty() && mode_state->changes == 0,
                "a CVD6 identity conflict rejects the whole joint observation without publishing partial mappings");
        } else if (scenario == ReservationTopologyFixtureKind::Cvd5) {
            require(mapped && observation.selected_topology == chast::DisplayDriverRecoverySelectedTopologyClass::LegacyCvd5 &&
                observation.topology_binding.recovery == fixture.topology_reference &&
                observation.output_mapping.classification == chast::DisplayRecoveryOutputMappingClass::UniqueBaselineMatch &&
                observation.runtime_candidates.candidates.empty() &&
                observation.topology_mapping.classification == chast::DisplayRecoveryTopologyMappingClass::EvidenceMissing &&
                mode_state->changes == 0,
                "legacy CVD5 remains explicitly unmapped while the independent CUT2/CPM1 observation stays read-only");
        } else if (scenario == ReservationTopologyFixtureKind::Cvd6NoModeOutput) {
            require(mapped && observation.selected_topology == chast::DisplayDriverRecoverySelectedTopologyClass::Cvd6 &&
                observation.runtime_candidates.mapping_complete &&
                observation.runtime_candidates.output_mapping.classification ==
                    chast::DisplayRecoveryOutputMappingClass::NotPresentInTopologyTransaction &&
                observation.runtime_candidates.candidates.size() == 3 &&
                std::all_of(observation.runtime_candidates.candidates.begin() + 1,
                    observation.runtime_candidates.candidates.end(), [](const auto& candidate) { return !candidate.output_present; }) &&
                mode_state->changes == 0,
                "a complete CVD6 map can explicitly report no overlap without guessing by output count or order");
        } else {
            const bool pending = scenario == ReservationTopologyFixtureKind::Cvd6Pending;
            const auto pending_candidate = std::find_if(observation.runtime_candidates.candidates.begin(),
                observation.runtime_candidates.candidates.end(), [](const auto& candidate) {
                    return candidate.kind == chast::DisplayRecoveryModeCandidateKind::TopologyPending;
                });
            require(mapped && observation.selected_topology == chast::DisplayDriverRecoverySelectedTopologyClass::Cvd6 &&
                observation.topology_binding.recovery == fixture.topology_reference &&
                observation.topology_mapping.classification == chast::DisplayRecoveryTopologyMappingClass::Complete &&
                observation.topology_mapping.has_pending == pending &&
                observation.runtime_candidates.mapping_complete &&
                observation.runtime_candidates.output_mapping.classification == chast::DisplayRecoveryOutputMappingClass::UniqueOutputMatch &&
                (pending ? pending_candidate != observation.runtime_candidates.candidates.end() :
                    pending_candidate == observation.runtime_candidates.candidates.end()) &&
                mode_state->changes == 0,
                "a selected CVD6 publishes exact CUT2 cross-mapping and mode candidates, including optional pending state");
        }
        reservation.reset();
        Handle topology_file, mode_file;
        topology_file.value = chast::open_display_topology_store(chast::display_topology_store_path(), &source.error);
        mode_file.value = chast::open_display_topology_store(chast::display_persistent_mode_store_path(), &source.error);
        require(topology_file.value != INVALID_HANDLE_VALUE && mode_file.value != INVALID_HANDLE_VALUE &&
            journal_bytes(topology_file.value) == topology_before && journal_bytes(mode_file.value) == mode_before,
            "joint observation never changes either selected journal");
    }
}

int recovery_reservation_owner(int argc, wchar_t** argv) {
    require(argc == 5, "coordinator reservation child receives exact operation and selected dependency IDs");
    Mapping mapping(map_name(), false);
    custody_load_context();
    const auto narrow = [](const wchar_t* value) {
        std::string out;
        for (; *value; ++value) out.push_back(static_cast<char>(*value));
        return out;
    };
    chast::DisplayDriverRecoverySelection selection{narrow(argv[3]), narrow(argv[4])};
    std::string error;
    auto reservation = chast::DisplayDriverRecoveryReservation::prepare(narrow(argv[2]), selection, &error);
    require(reservation && reservation->dependencies().size() == 2,
        "isolated owner retains both exact active dependencies and the joint display reservation");
    HANDLE marker = OpenMutexW(SYNCHRONIZE, FALSE, L"Local\\chast-display-privacy-v1");
    require(marker != nullptr, "coordinator reservation publishes its topology exclusion marker");
    CloseHandle(marker);
    InterlockedExchange(&state->ready, 1);
    Sleep(INFINITE);
    return 0;
}

int recovery_installer_blocker() {
    Mapping mapping(map_name(), false);
    InterlockedExchange(&state->ready, 1);
    Sleep(INFINITE);
    return 0;
}

void recovery_reservation_tests() {
    unsigned count = 0;
    recovery_reservation_cross_mapping_tests();
    {
        std::printf("\ncoordinator reservation exact dependencies and process death\n");
        CompensationBindingFixture fixture(4200 + ++count);
        bind_both_recovery_dependencies(fixture);
        auto& source = fixture.prepared.source;
        const auto topology_before = journal_bytes(fixture.topology.value);
        const auto mode_before = journal_bytes(fixture.persistent_mode.value);
        const auto lifecycle_before = journal_bytes(source.lifecycle.value);
        const auto compensation_before = journal_bytes(source.compensation.value);
        const auto read_path = [](const std::wstring& path) {
            Handle file;
            file.value = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
            require(file.value != INVALID_HANDLE_VALUE, "read only a fixture-owned CDB1 binding");
            return journal_bytes(file.value);
        };
        const auto topology_binding_before = read_path(fixture.topology_binding_path);
        const auto mode_binding_before = read_path(fixture.mode_binding_path);
        release_binding_fixture_handles(fixture);

        const auto map = L"chast-recovery-reservation-" + std::to_wstring(GetCurrentProcessId());
        SetEnvironmentVariableW(L"CHAST_INSTALLER_TEST_MAP", map.c_str());
        Mapping shared(map, true);
        std::wstring command = L"\"" + executable() + L"\" --recovery-reservation-owner " +
            std::wstring(source.operation.begin(), source.operation.end()) + L" " +
            std::wstring(fixture.topology_reference.identity.transaction_id.begin(), fixture.topology_reference.identity.transaction_id.end()) + L" " +
            std::wstring(fixture.mode_reference.identity.transaction_id.begin(), fixture.mode_reference.identity.transaction_id.end());
        STARTUPINFOW startup{}; startup.cb = sizeof(startup); PROCESS_INFORMATION child{};
        require(CreateProcessW(executable().c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
            nullptr, nullptr, &startup, &child), "launch isolated multi-transaction reservation owner");
        CloseHandle(child.hThread);
        struct ChildCleanup {
            HANDLE process;
            ~ChildCleanup() {
                if (!process) return;
                if (WaitForSingleObject(process, 0) == WAIT_TIMEOUT) {
                    TerminateProcess(process, 99);
                    WaitForSingleObject(process, 3000);
                }
                CloseHandle(process);
            }
        } child_cleanup{child.hProcess};
        require(until([&] { return state->ready != 0; }), "reservation owner reaches its pre-CCO1 hold point");
        Handle marker;
        marker.value = OpenMutexW(SYNCHRONIZE, FALSE, L"Local\\chast-display-privacy-v1");
        require(marker.value != nullptr &&
            chast::open_display_topology_store(chast::display_topology_store_path(), &source.error) == INVALID_HANDLE_VALUE &&
            chast::open_display_topology_store(chast::display_persistent_mode_store_path(), &source.error) == INVALID_HANDLE_VALUE &&
            chast::open_display_driver_lifecycle_store(chast::display_driver_lifecycle_pending_path(), source.operation,
                &source.error) == INVALID_HANDLE_VALUE && !state->writes,
            "joint reservation retains the marker and all three exclusive transaction journals without launching work");
        source.error.clear();
        auto competing_topology = chast::DisplayChangeLease::topology_for_recovery(&source.error);
        require(!competing_topology && !source.error.empty(),
            "a competing recovery owner cannot acquire the topology lease while the joint reservation is held");
        chast::DisplayDriverRecoverySelection selection{
            fixture.topology_reference.identity.transaction_id,
            fixture.mode_reference.identity.transaction_id};
        auto competing_reservation = chast::DisplayDriverRecoveryReservation::prepare(
            source.operation, selection, &source.error);
        require(!competing_reservation && !source.error.empty(),
            "a second coordinator cannot reserve the same active dependency set concurrently");
        const auto binding_is_held = [](const std::wstring& path) {
            Handle attempt;
            attempt.value = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
            return attempt.value == INVALID_HANDLE_VALUE && GetLastError() == ERROR_SHARING_VIOLATION;
        };
        require(binding_is_held(fixture.topology_binding_path) && binding_is_held(fixture.mode_binding_path),
            "reservation also retains both immutable CDB1 handles against replacement or mutation");
        CloseHandle(marker.value); marker.value = nullptr;
        stop(child.dwProcessId);
        require(WaitForSingleObject(child_cleanup.process, 5000) == WAIT_OBJECT_0,
            "terminate the isolated reservation owner before any recovery action");
        CloseHandle(child_cleanup.process); child_cleanup.process = nullptr;
        require(until([] {
            HANDLE active = OpenMutexW(SYNCHRONIZE, FALSE, L"Local\\chast-display-privacy-v1");
            if (active) { CloseHandle(active); return false; }
            return GetLastError() == ERROR_FILE_NOT_FOUND;
        }), "owner death releases the volatile multi-transaction topology reservation");

        auto replacement = chast::DisplayDriverRecoveryReservation::prepare(source.operation, selection, &source.error);
        require(replacement && replacement->dependencies().size() == 2,
            "a fresh coordinator can reacquire the exact reservation after owner death while durable decisions remain pending");
        replacement.reset();

        Handle life, compensation, topology, mode;
        life.value = chast::open_display_driver_lifecycle_store(chast::display_driver_lifecycle_pending_path(), source.operation, &source.error);
        compensation.value = life.value == INVALID_HANDLE_VALUE ? INVALID_HANDLE_VALUE :
            chast::open_display_driver_compensation_store(life.value, source.operation, &source.error);
        topology.value = chast::open_display_topology_store(chast::display_topology_store_path(), &source.error);
        mode.value = chast::open_display_topology_store(chast::display_persistent_mode_store_path(), &source.error);
        require(life.value != INVALID_HANDLE_VALUE && compensation.value != INVALID_HANDLE_VALUE &&
            topology.value != INVALID_HANDLE_VALUE && mode.value != INVALID_HANDLE_VALUE &&
            journal_bytes(life.value) == lifecycle_before && journal_bytes(compensation.value) == compensation_before &&
            journal_bytes(topology.value) == topology_before && journal_bytes(mode.value) == mode_before,
            "process death releases every file lock without changing CDL3, CDC3 or either desktop journal");
        const auto binding_unchanged = [&](const std::wstring& path, const std::vector<BYTE>& before) {
            Handle file;
            file.value = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
            return file.value != INVALID_HANDLE_VALUE && journal_bytes(file.value) == before;
        };
        require(binding_unchanged(fixture.topology_binding_path, topology_binding_before) &&
            binding_unchanged(fixture.mode_binding_path, mode_binding_before),
            "process death preserves both immutable CDB1 bindings byte-for-byte");
        CloseHandle(life.value); life.value = INVALID_HANDLE_VALUE;
        CloseHandle(compensation.value); compensation.value = INVALID_HANDLE_VALUE;
        CloseHandle(topology.value); topology.value = INVALID_HANDLE_VALUE;
        CloseHandle(mode.value); mode.value = INVALID_HANDLE_VALUE;
        require(DeleteFileW(chast::display_driver_compensation_pending_path().c_str()),
            "remove only the completed volatile test fixture's source-decision marker after all handles close");
        SetEnvironmentVariableW(L"CHAST_INSTALLER_TEST_MAP", nullptr);
    }

    const auto read_fixture_file = [](const std::wstring& path) {
        Handle file;
        file.value = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        require(file.value != INVALID_HANDLE_VALUE, "read only the selected fixture journal or binding");
        return journal_bytes(file.value);
    };
    for (const bool topology_only : {true, false}) {
        std::printf("\ncoordinator reservation single dependency %s\n", topology_only ? "topology" : "persistent-mode");
        CompensationBindingFixture fixture(4200 + ++count);
        auto& source = fixture.prepared.source;
        const auto decision = fixture.decision();
        const auto mode_before = journal_bytes(fixture.persistent_mode.value);
        std::vector<BYTE> mode_binding_before;
        chast::DisplayDriverRecoveryBinding binding;
        if (topology_only) {
            require(chast::bind_display_driver_recovery_reference(source.lifecycle.value, source.compensation.value,
                fixture.topology.value, chast::DisplayRecoveryKind::Topology, source.operation, decision, binding, &source.error),
                "bind only the selected topology transaction");
            CloseHandle(fixture.persistent_mode.value); fixture.persistent_mode.value = nullptr;
            require(DeleteFileW(chast::display_persistent_mode_store_path().c_str()),
                "remove only the unselected fixture persistent-mode journal");
        } else {
            require(chast::bind_display_driver_recovery_reference(source.lifecycle.value, source.compensation.value,
                fixture.persistent_mode.value, chast::DisplayRecoveryKind::PersistentMode,
                source.operation, decision, binding, &source.error), "bind only the selected persistent-mode transaction");
            mode_binding_before = read_fixture_file(fixture.mode_binding_path);
            CloseHandle(fixture.topology.value); fixture.topology.value = nullptr;
            require(DeleteFileW(chast::display_topology_store_path().c_str()),
                "remove only the unselected fixture topology journal");
        }
        release_binding_fixture_handles(fixture);
        const chast::DisplayDriverRecoverySelection selection{
            topology_only ? fixture.topology_reference.identity.transaction_id : std::string(),
            topology_only ? std::string() : fixture.mode_reference.identity.transaction_id};
        auto reservation = chast::DisplayDriverRecoveryReservation::prepare(source.operation, selection, &source.error);
        require(reservation && reservation->dependencies().size() == 1 &&
            reservation->dependencies().front().recovery.identity.kind ==
                (topology_only ? chast::DisplayRecoveryKind::Topology : chast::DisplayRecoveryKind::PersistentMode),
            "reservation accepts one exact active dependency only when the other fixed journal is absent");
        auto mode_state = std::make_shared<ReservationModeBackendState>();
        auto backend = std::make_shared<ReservationModeBackend>(mode_state);
        chast::DisplayDriverRecoveryPersistentModeObservation observation;
        observation.semantics.device = L"stale-result";
        if (topology_only) {
            require(!reservation->observe_selected_persistent_mode(observation, &source.error, backend) &&
                    observation.semantics.device.empty() && mode_state->changes == 0,
                "topology-only selection cannot observe an unselected persistent-mode journal");
        } else {
            const LONG changes_before = mode_state->changes;
            require(reservation->observe_selected_persistent_mode(observation, &source.error, backend) &&
                    observation.binding.recovery == fixture.mode_reference &&
                    observation.semantics.device == L"memory-display" &&
                    observation.semantics.monitor == L"\\\\?\\display#virtual" &&
                    observation.output_mapping.classification == chast::DisplayRecoveryOutputMappingClass::UniqueBaselineMatch &&
                    observation.output_mapping.uninstall_output_index == 1 &&
                    observation.output_mapping.monitor_instance == L"monitor\\old" &&
                    observation.output_mapping.target_adapter.LowPart == 10 &&
                    observation.output_mapping.target_id == 11 &&
                    observation.classification[0] == chast::PersistentModePlaneObservationClass::MatchesWanted &&
                    observation.classification[1] == chast::PersistentModePlaneObservationClass::MatchesOriginal &&
                    observation.observed.planes[0].width == 2560 && observation.observed.planes[1].width == 1600 &&
                    mode_state->changes == changes_before,
                "selected CPM1 observation validates CDB1, identity, and both runtime/saved planes without writes");
            mode_state->fail_saved_query = true;
            observation.semantics.device = L"stale-result";
            require(!reservation->observe_selected_persistent_mode(observation, &source.error, backend) &&
                    observation.semantics.device.empty() && observation.binding.operation_id.empty() &&
                    observation.output_mapping.classification == chast::DisplayRecoveryOutputMappingClass::EvidenceMissing &&
                    observation.output_mapping.uninstall_output_index == static_cast<size_t>(-1) &&
                    observation.observed.planes[0].width == 0 && observation.observed.planes[1].width == 0 &&
                    mode_state->changes == changes_before,
                "selected saved-plane observation failure clears all evidence and retains the exact pending journal");
        }
        reservation.reset();
        if (!topology_only)
            require(read_fixture_file(chast::display_persistent_mode_store_path()) == mode_before &&
                    read_fixture_file(fixture.mode_binding_path) == mode_binding_before,
                "observing selected CPM1 leaves its journal and immutable CDB1 bytes unchanged");
    }

    for (const std::string scenario : {"unselected-mode", "wrong-topology-id", "wrong-mode-id", "mode-owner",
        "topology-owner", "pending-command", "pending-finalization", "active-installer"}) {
        std::printf("\ncoordinator reservation refusal %s\n", scenario.c_str());
        CompensationBindingFixture fixture(4200 + ++count);
        bind_both_recovery_dependencies(fixture);
        auto& source = fixture.prepared.source;
        release_binding_fixture_handles(fixture);
        Handle blocker;
        if (scenario == "mode-owner") blocker.value = CreateMutexW(nullptr, FALSE, L"Local\\chast-display-modes-v1");
        if (scenario == "topology-owner") blocker.value = CreateMutexW(nullptr, FALSE, L"Local\\chast-display-privacy-v1");
        if (scenario == "pending-command") blocker.value = CreateEventW(nullptr, TRUE, TRUE, chast::display_driver_pending_name);
        if (scenario == "pending-finalization") blocker.value = CreateFileW(chast::display_driver_finalization_pending_path().c_str(),
            GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        Handle installer_job, installer_process, installer_thread;
        struct InstallerProcessCleanup {
            HANDLE process = nullptr;
            ~InstallerProcessCleanup() {
                if (process && WaitForSingleObject(process, 0) == WAIT_TIMEOUT) {
                    TerminateProcess(process, 99);
                    WaitForSingleObject(process, 3000);
                }
            }
        } installer_cleanup;
        std::wstring child_map;
        if (scenario == "active-installer") {
            child_map = L"chast-reservation-installer-" + std::to_wstring(GetCurrentProcessId());
            SetEnvironmentVariableW(L"CHAST_INSTALLER_TEST_MAP", child_map.c_str());
            Mapping shared(child_map, true);
            installer_job.value = CreateJobObjectW(nullptr, chast::display_installer_job_name);
            require(installer_job.value != nullptr && GetLastError() != ERROR_ALREADY_EXISTS,
                "create the isolated named installer job");
            JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
            limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
            require(SetInformationJobObject(installer_job.value, JobObjectExtendedLimitInformation, &limits, sizeof(limits)),
                "scope the synthetic installer job lifetime to this test fixture");
            std::wstring command = L"\"" + executable() + L"\" --recovery-installer-blocker";
            STARTUPINFOW startup{}; startup.cb = sizeof(startup); PROCESS_INFORMATION child{};
            require(CreateProcessW(executable().c_str(), command.data(), nullptr, nullptr, FALSE,
                CREATE_SUSPENDED | CREATE_NO_WINDOW, nullptr, nullptr, &startup, &child),
                "start an isolated process suspended before assigning it to the installer job");
            installer_process.value = child.hProcess;
            installer_cleanup.process = child.hProcess;
            installer_thread.value = child.hThread;
            require(AssignProcessToJobObject(installer_job.value, installer_process.value) &&
                ResumeThread(installer_thread.value) != DWORD(-1),
                "place only the synthetic blocker process in the active installer job");
            CloseHandle(installer_thread.value); installer_thread.value = nullptr;
            require(until([&] { return state->ready != 0; }), "synthetic installer descendant becomes active");
        }
        if (scenario == "pending-finalization")
            require(blocker.value != INVALID_HANDLE_VALUE, "create only the fixture finalization-conflict marker");
        else if (scenario == "mode-owner" || scenario == "topology-owner" || scenario == "pending-command")
            require(blocker.value != nullptr && GetLastError() != ERROR_ALREADY_EXISTS,
                "create only the named competing owner or pending marker in this isolated case");
        chast::DisplayDriverRecoverySelection selection{fixture.topology_reference.identity.transaction_id,
            scenario == "unselected-mode" ? std::string() : fixture.mode_reference.identity.transaction_id};
        if (scenario == "wrong-topology-id") selection.topology_transaction_id = std::string(32, 'f');
        if (scenario == "wrong-mode-id") selection.persistent_mode_transaction_id = std::string(32, 'f');
        auto reservation = chast::DisplayDriverRecoveryReservation::prepare(source.operation, selection, &source.error);
        require(!reservation && !source.error.empty(), "reservation fails closed on incomplete selection, wrong identity or any competing owner");
        if (scenario == "mode-owner" || scenario == "pending-command" || scenario == "pending-finalization") {
            Handle topology;
            topology.value = OpenMutexW(SYNCHRONIZE, FALSE, L"Local\\chast-display-privacy-v1");
            require(!topology.value && GetLastError() == ERROR_FILE_NOT_FOUND,
                "failed acquisition never publishes a partial topology lease");
        }
        Handle topology_journal;
        topology_journal.value = chast::open_display_topology_store(chast::display_topology_store_path(), &source.error);
        require(topology_journal.value != INVALID_HANDLE_VALUE,
            "failed acquisition releases the exact desktop journals it opened");
        if (scenario == "active-installer") {
            TerminateProcess(installer_process.value, 99);
            require(WaitForSingleObject(installer_process.value, 3000) == WAIT_OBJECT_0,
                "stop only the synthetic process assigned to the test installer job");
            CloseHandle(installer_process.value);
            installer_process.value = nullptr;
            installer_cleanup.process = nullptr;
            SetEnvironmentVariableW(L"CHAST_INSTALLER_TEST_MAP", nullptr);
        }
        if (scenario == "pending-finalization") {
            CloseHandle(blocker.value); blocker.value = nullptr;
            require(DeleteFileW(chast::display_driver_finalization_pending_path().c_str()),
                "remove only the fixture-owned finalization conflict marker");
        }
    }
    std::printf("coordinator recovery reservation scenarios: %u PASS\n", count);
}
} // namespace
