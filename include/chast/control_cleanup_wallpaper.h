#pragma once
#include "chast/control_cleanup_journal.h"
#include "chast/wallpaper.h"

namespace chast {
bool encode_control_cleanup_wallpaper_intent(const WallpaperIntent&, std::vector<uint8_t>&, std::string*);
bool encode_control_cleanup_wallpaper_result(const WallpaperResult&, std::vector<uint8_t>&, std::string*);
bool decode_control_cleanup_wallpaper_intent(const std::vector<uint8_t>&, WallpaperIntent&, std::string*);
bool decode_control_cleanup_wallpaper_result(const std::vector<uint8_t>&, WallpaperResult&, std::string*);

// One original baseline owner, even while several viewers share its leases.
// It can only be completed from this actual backend's exact saved outcomes.
class ControlCleanupWallpaperJournal : public std::enable_shared_from_this<ControlCleanupWallpaperJournal> {
public:
    static std::shared_ptr<ControlCleanupWallpaperJournal> allocate(std::shared_ptr<ControlCleanupJournal>,
        const ControlCleanupContext&, uint64_t resource, std::string* error);
    ~ControlCleanupWallpaperJournal();
    WallpaperObserver observer();
    bool bind_original();
    bool begin_retirement(std::string*);
    bool complete_retirement(const WallpaperObjectCleanupStatus&, std::string*);
    bool retire_unused(std::string*);
    bool verified() const;
    const std::string& object_id() const;
    uint64_t resource_id() const;
    const ControlCleanupContext& context() const;
    std::shared_ptr<ControlCleanupJournal> store() const;
private:
    struct Impl;
    explicit ControlCleanupWallpaperJournal(std::unique_ptr<Impl>);
    bool prepare_owner(const WallpaperDesktopContext&);
    bool prepare(const WallpaperIntent&);
    bool not_submitted(const WallpaperIntent&);
    bool complete(const WallpaperResult&);
    bool recover_cleanup(uint64_t);
    std::unique_ptr<Impl> impl_;
};

struct WallpaperLeaseCleanupStatus {
    WallpaperCleanupStatus cleanup;
    std::string lease_id, baseline_id;
    uint64_t effect_sequence = 0;
    bool acquired = false, acquisition_known = false, release_known = false;
    bool complete() const { return acquisition_known && release_known && cleanup.complete(); }
};
class ControlCleanupWallpaperLeaseJournal;
// An observation retains the actual shared counter owner without occupying a
// viewer lease. Cleanup closes and schedules that owner; it never adopts a
// fresh counter after an acknowledgment was lost.
class IControlCleanupWallpaperLeaseOwner {
public:
    virtual ~IControlCleanupWallpaperLeaseOwner() = default;
    virtual void close_admission() = 0;
    virtual WallpaperLeaseCleanupStatus cleanup() = 0;
    virtual WallpaperLeaseCleanupStatus status() const = 0;
    virtual WallpaperObjectCleanupStatus poll_baseline_cleanup() = 0;
    virtual std::shared_ptr<IObservedWallpaperRemoval> baseline_backend() const = 0;
    virtual std::shared_ptr<ControlCleanupWallpaperJournal> baseline_journal() const = 0;
    virtual std::shared_ptr<ControlCleanupWallpaperLeaseJournal> lease_journal() const = 0;
};
class ControlCleanupWallpaperLeaseJournal {
public:
    static std::shared_ptr<ControlCleanupWallpaperLeaseJournal> allocate(std::shared_ptr<ControlCleanupJournal>,
        const ControlCleanupContext&, uint64_t resource, std::string*);
    ~ControlCleanupWallpaperLeaseJournal();
    bool bind_original();
    bool publish_preparation(std::shared_ptr<ControlCleanupWallpaperJournal>, std::string*);
    bool prepare_effect(bool acquire, uint64_t count, uint64_t generation, uint64_t& sequence, std::string*);
    bool observe_effect(uint64_t sequence, uint64_t before, uint64_t after, uint64_t generation, std::string*);
    bool not_submitted(uint64_t sequence, std::string*);
    bool recover(std::string*);
    bool begin_retirement(std::string*);
    bool complete_retirement(const WallpaperLeaseCleanupStatus&, std::string*);
    bool retire_unused(std::string*);
    bool verified() const;
    uint64_t resource_id() const;
    const std::string& lease_id() const;
private:
    struct Impl;
    explicit ControlCleanupWallpaperLeaseJournal(std::unique_ptr<Impl>);
    std::unique_ptr<Impl> impl_;
};
}
