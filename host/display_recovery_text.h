#pragma once
#include "chast/protocol.h"
#include "i18n.h"

namespace chast::host {
inline std::wstring display_recovery_text(const DisplayRecoveryState& state) {
    if (state.pending || state.topology_pending) return std::wstring(tr(L"显示恢复未完成：")) +
        std::to_wstring(uint64_t(state.pending) + state.topology_pending);
    if (!state.occupancy_known) return tr(L"显示恢复状态未知");
    if (state.topology_busy) return tr(L"显示布局正在使用或恢复");
    if (state.modes_busy) return tr(L"临时分辨率正在使用或恢复");
    if (state.skipped || state.topology_skipped) return tr(L"已保留外部显示更改");
    if (state.topology_restored) return std::wstring(tr(L"已完成显示布局恢复：")) + std::to_wstring(state.topology_restored);
    if (state.restored) return std::wstring(tr(L"已完成分辨率恢复：")) + std::to_wstring(state.restored);
    return {};
}
}
