#pragma once
#include "chast/control_cleanup_admission.h"
#include "chast/file_transfer.h"
#include "file_send_cleanup.h"

namespace chast {
std::shared_ptr<FileReader> open_durable_file_source(const std::shared_ptr<ControlCleanupAdmission>&,
    const std::shared_ptr<FileSendCleanup>&, const std::filesystem::path&, std::shared_ptr<void>, std::string*,
    FileAccessApiProvider = {}, FileAccessScopeApiProvider = {}, FileObjectApiProvider = {}, uint64_t* modified_time = nullptr);
}
