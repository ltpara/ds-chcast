#pragma once

// Virtual display support for headless hosts.
//
// A machine with no monitor gives the capture API nothing to read. This
// module detects an installed provider, reports whether a virtual monitor is
// active, and reserves the install/toggle interface for the elevated slices.
// Detection and classification are split so the decisions can be tested on a
// machine without a driver.

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace chast {

class DisplayChangeLease;

// When the worker makes sure a virtual display exists before capturing.
// Off: only the operator enables one from the tray. Auto: create one when the
// machine has no active display (headless). On: always create one.
enum class VirtualDisplayPolicy {
    Off,
    Auto,
    On,
};

enum class VirtualDisplayProviderKind {
    None,
    Usbmmidd,
    Vdd,
};

enum class VirtualDisplayState {
    Unsupported,
    NotInstalled,
    Installed,
    Active,
    Error,
};

struct VirtualDisplayMode {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t refresh_hz = 60;
};

struct VirtualDisplayStatus {
    VirtualDisplayProviderKind provider = VirtualDisplayProviderKind::None;
    VirtualDisplayState state = VirtualDisplayState::Unsupported;
    uint32_t active_monitors = 0;
    uint32_t max_monitors = 0;
    // UTF-8 diagnostic for the tray, logs and the status file.
    std::string detail;
};

inline constexpr uint32_t kMaxVirtualDisplayMonitors = 4;

// Facts gathered from the machine, kept separate from the decision so a
// hypothetical machine can be classified in tests.
struct VirtualDisplayProbe {
    bool platform_supported = false;
    // Why platform_supported is false; empty when it is true.
    std::string platform_reason;
    // A present display device carries the usbmmidd hardware id or service.
    bool adapter_present = false;
    // The usbmmidd UMDF service key exists, which means the driver is
    // installed even when no adapter is present right now.
    bool service_registered = false;
    uint32_t active_monitors = 0;
    // Non-empty when the scan itself failed; the classifier then reports an
    // error instead of pretending the driver is missing.
    std::string scan_error;
    // Non-empty when another IddCx virtual display driver is present.
    // Installing a second one would fight over the display topology, so the
    // caller reports the conflict instead of attempting coexistence.
    std::string conflicting_driver;
    // Normalized PnP instance identities from the same complete observation.
    // Empty on scan_error; never interpret a partial list as zero outputs.
    std::vector<std::wstring> adapter_instances;
    std::vector<std::wstring> monitor_instances;
};

VirtualDisplayStatus classify_virtual_display_probe(const VirtualDisplayProbe& probe);

// Read-only scan of the machine: no driver is opened or changed.
VirtualDisplayProbe probe_virtual_display();
VirtualDisplayProviderKind detect_virtual_display_provider();

// Resolve a CCD monitor interface through its PnP ancestry. Friendly names
// are deliberately excluded from provider identity checks.
bool is_usbmmidd_monitor(const std::wstring& monitor_interface);
std::wstring virtual_display_device_name(const std::wstring& monitor_interface);
bool virtual_display_privacy_busy();
// Attach already plugged-in usbmmidd outputs without changing physical
// outputs. Used after privacy restored a topology that predates the monitor.
// Successful attachments remain enabled. Incomplete writes are independently
// recovered; a headless baseline never restores by removing its only output.
bool attach_virtual_display_outputs(uint32_t count, std::string* error,
                                    const DisplayChangeLease* owner = nullptr);
// Arms layout recovery before a provider count change, then attaches (when
// requested) and retains a verified persistent result. Failed removal leaves
// the deleted PnP instance unrecreated; the guardian only restores available
// display layout and preserves pending state when observations are unknown.
bool change_and_attach_virtual_display_outputs(uint32_t count, const DisplayChangeLease& owner,
    const std::function<bool(const DisplayChangeLease&, std::string*)>& change, std::string* error);
bool create_and_attach_virtual_display_outputs(uint32_t count, const DisplayChangeLease& owner,
    const std::function<bool(const DisplayChangeLease&, std::string*)>& create, std::string* error);

// Exact resolution first, then the nearest aspect ratio, then the nearest
// area. An empty list yields the 1920x1080 fallback.
VirtualDisplayMode select_virtual_display_mode(const std::vector<VirtualDisplayMode>& modes,
                                               uint32_t width, uint32_t height);

// usbmmidd's documented default modes, also the fallback while the driver is
// not active and its live list cannot be read.
const std::vector<VirtualDisplayMode>& usbmmidd_default_modes();

const char* virtual_display_provider_name(VirtualDisplayProviderKind kind);
const char* virtual_display_state_name(VirtualDisplayState state);

// WIDTHxHEIGHT, normalized to lowercase without spaces. Width must be
// 640..7680 and height 480..4320; anything else is rejected so a typo cannot
// ask the driver for an absurd mode.
bool parse_virtual_display_resolution(const std::string& input, std::string& normalized);

enum class VirtualDisplayAction {
    // Nothing to do: the policy is off, or a prior check already ruled the
    // machine out (unsupported, conflicting driver, no active display).
    None,
    // The policy wants a virtual display but the machine cannot provide one
    // without an explicit install or operator action.
    Skip,
    // Make the provider match target_monitors and apply the preferred mode.
    Ensure,
};

struct VirtualDisplayPlan {
    VirtualDisplayAction action = VirtualDisplayAction::None;
    uint32_t target_monitors = 0;
    VirtualDisplayMode mode{};
    bool apply_mode = false;
    // Why the plan was skipped, or what it is about to do. UTF-8 for logs.
    std::string reason;
};

// Decides what the worker should do before capturing. Pure: the probe facts
// and the mode list come from the caller so the headless and installed cases
// can be exercised without a driver.
VirtualDisplayPlan plan_virtual_display(VirtualDisplayPolicy policy,
                                        uint32_t requested_monitors,
                                        const std::string& requested_resolution,
                                        const std::vector<VirtualDisplayMode>& modes,
                                        const VirtualDisplayStatus& status,
                                        bool active_display_present);

struct VirtualDisplayPrepareResult {
    VirtualDisplayPlan plan;
    // Status after any change; the status before the call when nothing ran.
    VirtualDisplayStatus status;
    bool monitors_applied = false;
    bool mode_applied = false;
    // One UTF-8 line for the worker log and the tray detail.
    std::string detail;
};

// %ProgramData%\chast\virtual-display.json. The elevated CLI writes it; the
// tray and worker only read it.
struct VirtualDisplayInstallRecord {
    std::string provider = "usbmmidd";
    std::string package_version;
    std::string package_sha256;
    std::string installed_at;
    std::string transaction_id;
    bool owned = true;
    std::string last_error;
};

struct VirtualDisplayInstallTransaction {
    bool previous_present = false;
    VirtualDisplayInstallRecord previous;
    VirtualDisplayInstallRecord resulting;
};

class VirtualDisplayProvider {
  public:
    virtual ~VirtualDisplayProvider() = default;
    virtual VirtualDisplayProviderKind kind() const = 0;
    virtual VirtualDisplayStatus status() const = 0;
    virtual std::vector<VirtualDisplayMode> modes() const = 0;
    // CLI callers share their existing topology capability; direct calls must
    // acquire one. Installer supervision retains it until descendants exit.
    virtual bool install(std::string* error, const DisplayChangeLease* owner = nullptr) = 0;
    // The CLI supplies a durable install ownership transaction. Other callers
    // keep the ordinary install behavior and do not claim package ownership.
    virtual bool install_transaction(std::string* error, const DisplayChangeLease* owner,
                                     const VirtualDisplayInstallTransaction* transaction) {
        (void)transaction;
        return install(error, owner);
    }
    virtual bool uninstall(std::string* error, const DisplayChangeLease* owner = nullptr) = 0;
    // An existing temporary-layout guardian can supply its capability and
    // attach=false; it must perform attachment through its own recorded writes.
    // The default persistent path independently guards and commits attachment.
    virtual bool set_monitor_count(uint32_t count, std::string* error,
                                   const DisplayChangeLease* owner = nullptr,
                                   bool attach = true) = 0;
    virtual bool select_mode(const VirtualDisplayMode& mode, std::string* error,
                              const DisplayChangeLease* owner = nullptr) = 0;
};

// Executes the plan through the provider. Never fails the session: a missing
// driver or a provider error is reported in detail and the caller continues.
VirtualDisplayPrepareResult prepare_virtual_display(
    VirtualDisplayPolicy policy, uint32_t requested_monitors,
    const std::string& requested_resolution, VirtualDisplayProvider* provider,
    bool active_display_present);

// Only Usbmmidd is implemented; None and Vdd return nullptr. The provider is
// usable before the driver is installed: status() reports NotInstalled and the
// elevated actions verify the packaged driver before changing the machine.
std::unique_ptr<VirtualDisplayProvider> make_virtual_display_provider(
    VirtualDisplayProviderKind kind, const std::wstring& package_dir);

// <executable directory>\drivers\usbmmidd_v2, the layout the installer writes.
std::wstring default_virtual_display_package_dir();

// %ProgramData%\chast\vdisplay.log, where the elevated CLI records each step.
std::wstring virtual_display_log_path();
// Last non-empty line of that log, for the tray's failure message. Empty when
// the log is missing or blank.
std::string virtual_display_log_tail();

// ----- driver package and install record (PLAT-01b) -----

enum class VirtualDisplayPackageStatus {
    Ok,
    Unsupported,
    Missing,
    HashMismatch,
    SignatureMismatch,
    // A path is a reparse point, or its owner/DACL lets an unprivileged
    // account change the package. Such a package is never trusted.
    UntrustedAcl,
};

struct VirtualDisplayManifestEntry {
    std::string sha256;
    // Relative path normalized to '/' separators.
    std::string path;
};

class VirtualDisplayPackageGuard;

VirtualDisplayPackageStatus verify_virtual_display_package(
    const std::wstring& package_dir, std::string* detail, std::string* package_version,
    std::string* package_sha256, VirtualDisplayPackageGuard* guard);

// Holds the verified package files open for reading only, which makes writes,
// deletes and renames fail until the guard is destroyed or reset. The package
// directory is held too, so it cannot be renamed while the elevated installer
// runs. Verification fills the guard; the provider keeps it alive across
// CreateProcess.
class VirtualDisplayPackageGuard {
  public:
    VirtualDisplayPackageGuard();
    ~VirtualDisplayPackageGuard();
    VirtualDisplayPackageGuard(VirtualDisplayPackageGuard&&) noexcept;
    VirtualDisplayPackageGuard& operator=(VirtualDisplayPackageGuard&&) noexcept;
    VirtualDisplayPackageGuard(const VirtualDisplayPackageGuard&) = delete;
    VirtualDisplayPackageGuard& operator=(const VirtualDisplayPackageGuard&) = delete;

    void reset();
    bool active() const;
    // Internal Windows supervisor input; duplicate these verified handles,
    // never reopen the package by path after the original owner exits.
    std::vector<uintptr_t> native_handles() const;

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    friend VirtualDisplayPackageStatus verify_virtual_display_package(
        const std::wstring&, std::string*, std::string*, std::string*,
        VirtualDisplayPackageGuard*);
};

// Parses a sha256sum-style manifest: "<64 hex>  <relative path>" per line,
// with optional '#' comments and blank lines. Paths must stay inside the
// package directory.
bool parse_virtual_display_manifest(const std::string& text,
                                    std::vector<VirtualDisplayManifestEntry>* entries,
                                    std::string* error);

bool sha256_file_hex(const std::wstring& path, std::string* hex, std::string* error);

// The package must contain deviceinstaller64.exe, usbmmidd.inf, usbmmidd.cat,
// x64/usbmmidd.dll, Win32/usbmmidd.dll, License.txt and manifest.sha256.
// Every manifest entry is hashed from a held handle, every path is opened
// without following a reparse point, and owners/DACLs must keep other accounts
// from changing the files. usbmmidd.cat must also carry a valid Authenticode
// signature and name the Microsoft Windows Hardware Compatibility Publisher:
// the official package ships deviceinstaller64.exe unsigned, and the catalog is
// what Windows trusts for the driver payload. Passing a guard keeps the
// verified handles open for the following elevated install step.
VirtualDisplayPackageStatus verify_virtual_display_package(
    const std::wstring& package_dir, std::string* detail,
    std::string* package_version = nullptr, std::string* package_sha256 = nullptr,
    VirtualDisplayPackageGuard* guard = nullptr);

bool verify_authenticode(const std::wstring& path, std::string* error);

// Verifies a catalog file's Authenticode signature and requires its signer to
// be the Microsoft Windows Hardware Compatibility Publisher. A trusted
// signature from any other publisher is rejected.
bool verify_catalog_signature(const std::wstring& path, std::string* error);

std::string virtual_display_install_json(const VirtualDisplayInstallRecord& record);
bool parse_virtual_display_install_json(const std::string& text,
                                        VirtualDisplayInstallRecord* record,
                                        std::string* error);
std::string virtual_display_timestamp_utc();

// Reads the record written by the elevated CLI. False when the state
// directory is missing or untrusted, the file is unreadable, or the JSON is
// corrupt; all of those are treated as absent.
bool read_install_record(VirtualDisplayInstallRecord* record);

// Creates %ProgramData%\chast when needed and replaces its DACL with a
// protected one: SYSTEM and Administrators have full control, Users may only
// read. The directory must not be a reparse point. A pre-existing record or
// log that other accounts could change is discarded rather than trusted.
// Requires an elevated token (it takes ownership as Administrators).
bool harden_virtual_display_state_directory(std::string* error);

// True when the state directory exists, is not a reparse point, and only
// SYSTEM or Administrators can change it.
bool virtual_display_state_directory_trusted();

// Writes the record through a randomly named temporary file with a protected
// DACL and an Administrators owner, then atomically replaces the record. The
// state directory must already be hardened.
bool write_install_record(const VirtualDisplayInstallRecord& record, std::string* error);

// Called only after a durable install transaction has a terminal, confirmed
// device effect. Applies the new record only if current state still matches
// the captured prior record, and is safe to retry after a partial recovery.
bool commit_virtual_display_install_transaction(bool previous_present,
    const std::string& previous_json, const std::string& resulting_json,
    std::string* error);

// Persist ownership before enabling monitors. A failed enable keeps the
// record available for retry/uninstall; a failed write prevents activation.
int finish_virtual_display_install(VirtualDisplayProvider& provider,
                                   VirtualDisplayInstallRecord record, uint32_t count,
                                   std::string* error, const DisplayChangeLease* owner = nullptr);

enum class VdisplayAction {
    None,
    Install,
    Uninstall,
    SetCount,
    Status,
    Recover,
    Compensate,
    FinalizeCompensation,
    CreateRecoveryPlan,
    ReviewRecoveryPlan,
    ApproveRecoveryPlan,
    VerifyRecoveryPlan,
    ExecuteRecoveryPlan,
};

struct VdisplayCommand {
    VdisplayAction action = VdisplayAction::None;
    std::wstring package_dir;
    uint32_t count = 1;
    std::wstring log_path;
    bool acknowledge_unchanged_install = false;
    bool acknowledge_abandoned_uninstall = false;
    std::string operation_id;
    bool approve_rollback = false;
    std::string recovery_plan_layout_target;
    std::string recovery_plan_topology_disposition;
    std::string recovery_plan_mode_disposition;
    std::string recovery_plan_runtime_target;
    std::string recovery_plan_saved_target;
    std::string recovery_plan_sha256;
    std::string error;
};

// Parses the arguments after "--vdisplay". install needs --package and an
// optional --count 1..4 (default 1); set-count takes 0..4; status needs
// neither. recover only reconciles the fixed durable journal, never replays
// driver commands; explicit acknowledgment options only retire stable,
// audited no-change install or abandoned-uninstall observations. --log overrides the default
// %ProgramData%\chast\vdisplay.log. compensate requires --operation <32 lowercase
// hex digits> --approve-rollback; finalize-compensation requires only that ID
// and completes previously verified archival without any device action.
// review-recovery-plan displays the exact pending multi-transaction plan;
// create-recovery-plan requires an operation, a complete layout target and
// explicit dispositions/targets for each active source; its output remains
// pending until separately reviewed and approved. approve-recovery-plan
// requires --sha256 with its full displayed hash. verify-recovery-plan runs
// only approved read-only verification actions and leaves source journals pending.
// execute-recovery-plan runs only the implemented, exactly approved layout
// restore/verification subset; unsupported mode and PnP actions fail before progress.
VdisplayCommand parse_vdisplay_command(const std::vector<std::wstring>& args);

// Runs a parsed command, logs one line per step and returns the documented
// exit code. install/uninstall/set-count require an elevated token and never
// run automatically from the service.
int run_vdisplay_command(const std::vector<std::wstring>& args);

inline constexpr int kVdisplayExitOk = 0;
inline constexpr int kVdisplayExitUsage = 2;
inline constexpr int kVdisplayExitPackage = 3;
inline constexpr int kVdisplayExitSignature = 4;
inline constexpr int kVdisplayExitInstall = 5;
inline constexpr int kVdisplayExitNoDevice = 6;
inline constexpr int kVdisplayExitUninstall = 7;
inline constexpr int kVdisplayExitUnsupported = 8;
inline constexpr int kVdisplayExitCount = 9;

bool virtual_display_platform_supported(std::string* reason);

}  // namespace chast
