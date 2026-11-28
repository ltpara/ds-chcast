import 'package:flutter/material.dart';

import '../l10n.dart';
import '../viewer_bridge.dart';

/// Host-wide observations. A released lease alone never proves restoration.
class DisplayRecoveryNotice extends StatelessWidget {
  const DisplayRecoveryNotice({super.key, required this.status});
  final ViewerStatus status;

  @override
  Widget build(BuildContext context) {
    if (!status.isLive || status.filesOnly || !status.displayRecoveryReceived) {
      return const SizedBox.shrink();
    }
    final String title;
    final bool warning;
    final pending =
        status.displayRecoveryPending + status.displayTopologyPending;
    if (pending > 0) {
      title = tr('主机仍有 {n} 项显示恢复未完成', {'n': pending});
      warning = true;
    } else if (!status.displayOccupancyKnown) {
      title = tr('暂时无法确认主机显示恢复状态');
      warning = true;
    } else if (status.displayTopologyBusy) {
      title = tr('主机显示布局正在使用或恢复');
      warning = false;
    } else if (status.displayModesBusy) {
      title = tr('主机临时分辨率正在使用或恢复');
      warning = false;
    } else if (status.displayRecoverySkipped > 0 ||
        status.displayTopologySkipped > 0) {
      title = tr('已保留主机外部显示更改');
      warning = false;
    } else if (status.displayTopologyRestored > 0) {
      title = tr('主机已完成 {n} 项显示布局恢复', {'n': status.displayTopologyRestored});
      warning = false;
    } else if (status.displayRecoveryRestored > 0) {
      title = tr('主机已完成 {n} 项分辨率恢复', {'n': status.displayRecoveryRestored});
      warning = false;
    } else {
      return const SizedBox.shrink();
    }
    final details = <String>[
      if (status.displayRecoveryPending > 0 &&
          status.displayRecoveryError.isNotEmpty)
        status.displayRecoveryError,
      if (status.displayTopologyPending > 0 &&
          status.displayTopologyError.isNotEmpty)
        tr('显示布局：{reason}', {'reason': status.displayTopologyError}),
      if (status.displayRecoveryRestored > 0 ||
          status.displayRecoverySkipped > 0)
        tr('本次主机运行：已恢复 {restored} 项，因外部更改跳过 {skipped} 项', {
          'restored': status.displayRecoveryRestored,
          'skipped': status.displayRecoverySkipped,
        }),
      if (status.displayTopologyRestored > 0 ||
          status.displayTopologySkipped > 0)
        tr('本次主机运行：布局已恢复 {restored} 项，因外部更改跳过 {skipped} 项', {
          'restored': status.displayTopologyRestored,
          'skipped': status.displayTopologySkipped,
        }),
    ];
    final detail = details.join('\n');
    return Tooltip(
      message: [title, if (detail.isNotEmpty) detail].join('\n'),
      child: Semantics(
        liveRegion: warning,
        child: Container(
          key: const Key('display-recovery-notice'),
          padding: const EdgeInsets.symmetric(horizontal: 12, vertical: 8),
          decoration: BoxDecoration(
            color: const Color(0xf224252b),
            borderRadius: BorderRadius.circular(10),
            border: Border.all(
              color: warning ? Colors.orangeAccent : Colors.white24,
            ),
          ),
          child: Row(
            mainAxisSize: MainAxisSize.min,
            children: [
              Icon(
                warning ? Icons.warning_amber_rounded : Icons.monitor_rounded,
                color: warning ? Colors.orangeAccent : Colors.white70,
                size: 18,
              ),
              const SizedBox(width: 8),
              Flexible(
                child: Column(
                  mainAxisSize: MainAxisSize.min,
                  crossAxisAlignment: CrossAxisAlignment.start,
                  children: [
                    Text(
                      title,
                      maxLines: 2,
                      overflow: TextOverflow.ellipsis,
                      style: const TextStyle(color: Colors.white),
                    ),
                    for (final line in details)
                      Text(
                        line,
                        maxLines: 2,
                        overflow: TextOverflow.ellipsis,
                        style: const TextStyle(
                          color: Colors.white70,
                          fontSize: 12,
                        ),
                      ),
                  ],
                ),
              ),
            ],
          ),
        ),
      ),
    );
  }
}
