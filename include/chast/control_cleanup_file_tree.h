#pragma once

#include "chast/control_cleanup_admission.h"
#include "chast/file_transfer.h"

namespace chast {
// The table contains only directories created by this original admission.
// Existing pathnames never supply a parent capability or an owned object.
class ControlCleanupFileTree {
public:
    static std::shared_ptr<ControlCleanupFileTree> create(const std::shared_ptr<ControlCleanupAdmission>&,
        const std::filesystem::path& base, const std::shared_ptr<ControlCleanupBarrierJournal>&,
        std::string*, DirectoryApiProvider = {}, FileObjectApiProvider = {});
    ~ControlCleanupFileTree();
    bool ready() const;
    const std::string& directory() const;
    const std::string& generation() const;
    bool ensure_directory(const std::string& relative, std::string*);
    // options.directory must be the original tree root. Resume and replacement
    // require their own original-resource plan before this path can use them.
    std::unique_ptr<FileReceiver> receive(const FileReceiveOptions&, std::string*, FileCleanupObservation* = nullptr);
private:
    struct Impl;
    explicit ControlCleanupFileTree(std::unique_ptr<Impl>);
    std::unique_ptr<Impl> impl_;
};
} // namespace chast
