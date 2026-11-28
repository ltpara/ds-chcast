import 'dart:io';
import 'dart:ui' as ui;

import 'package:chast_viewer/l10n.dart';
import 'package:chast_viewer/viewer_bridge.dart';
import 'package:chast_viewer/widgets/display_recovery_notice.dart';
import 'package:flutter/material.dart';
import 'package:flutter/rendering.dart';
import 'package:flutter/services.dart';
import 'package:flutter_test/flutter_test.dart';

ViewerStatus status([Map<String, Object?> values = const {}]) =>
    ViewerStatus.fromMap({
      'state': 'streaming',
      'displayRecoveryReceived': true,
      'displayOccupancyKnown': true,
      ...values,
    });

Future<void> show(WidgetTester tester, ViewerStatus value) => tester.pumpWidget(
  MaterialApp(
    home: Scaffold(
      body: Align(
        alignment: Alignment.topLeft,
        child: SizedBox(
          width: 340,
          child: DisplayRecoveryNotice(status: value),
        ),
      ),
    ),
  ),
);

void main() {
  setUp(() => AppLanguage.current.value = kLanguageChinese);
  tearDown(() => AppLanguage.current.value = kLanguageChinese);
  testWidgets(
    'topology failures and results remain separate from resolution modes',
    (tester) async {
      await show(
        tester,
        status({
          'displayRecoveryPending': 1,
          'displayRecoveryError': 'mode driver rejected restore',
          'displayTopologyPending': 2,
          'displayTopologyError': 'topology guardian is retrying',
          'displayRecoveryRestored': 4,
          'displayTopologyRestored': 3,
          'displayTopologySkipped': 1,
        }),
      );
      expect(find.text('主机仍有 3 项显示恢复未完成'), findsOneWidget);
      expect(
        find.textContaining('mode driver rejected restore'),
        findsOneWidget,
      );
      expect(find.text('显示布局：topology guardian is retrying'), findsOneWidget);
      expect(find.text('本次主机运行：布局已恢复 3 项，因外部更改跳过 1 项'), findsOneWidget);
      await show(tester, status({'displayTopologyRestored': 3}));
      expect(find.text('主机已完成 3 项显示布局恢复'), findsOneWidget);
      expect(find.textContaining('分辨率恢复'), findsNothing);
      await show(
        tester,
        status({'displayTopologyRestored': 3, 'displayTopologySkipped': 1}),
      );
      expect(find.text('已保留主机外部显示更改'), findsOneWidget);
    },
  );
  testWidgets(
    'topology completion never overrides remaining occupancy or unknown state',
    (tester) async {
      await show(
        tester,
        status({'displayTopologyRestored': 1, 'displayTopologyBusy': true}),
      );
      expect(find.text('主机显示布局正在使用或恢复'), findsOneWidget);
      await show(
        tester,
        status({'displayTopologyRestored': 1, 'displayOccupancyKnown': false}),
      );
      expect(find.text('暂时无法确认主机显示恢复状态'), findsOneWidget);
      final fresh = ViewerStatus.fromMap({'state': 'streaming'});
      expect(fresh.displayTopologyPending, 0);
      expect(fresh.displayTopologyRestored, 0);
      expect(fresh.displayTopologySkipped, 0);
      expect(fresh.displayTopologyError, isEmpty);
    },
  );
  testWidgets('pending state retains reason and outranks old success', (
    tester,
  ) async {
    final value = status({
      'displayRecoveryPending': 2,
      'displayRecoveryError': 'driver refuses restore',
      'displayRecoveryRestored': 4,
      'displayRecoverySkipped': 1,
    });
    await show(tester, value);
    expect(find.text('主机仍有 2 项显示恢复未完成'), findsOneWidget);
    expect(find.textContaining('driver refuses restore'), findsOneWidget);
    await show(tester, value);
    expect(find.byKey(const Key('display-recovery-notice')), findsOneWidget);
    expect(tester.takeException(), isNull);
  });
  testWidgets(
    'empty local queue cannot hide independent guardian or unknown ownership',
    (tester) async {
      await show(
        tester,
        status({'displayModesBusy': true, 'displayRecoveryRestored': 3}),
      );
      expect(find.text('主机临时分辨率正在使用或恢复'), findsOneWidget);
      expect(find.text('主机已完成 3 项分辨率恢复'), findsNothing);
      await show(tester, status({'displayTopologyBusy': true}));
      expect(find.text('主机显示布局正在使用或恢复'), findsOneWidget);
      await show(
        tester,
        status({'displayOccupancyKnown': false, 'displayRecoveryRestored': 3}),
      );
      expect(find.text('暂时无法确认主机显示恢复状态'), findsOneWidget);
    },
  );
  testWidgets('restored and externally skipped results have different text', (
    tester,
  ) async {
    await show(tester, status({'displayRecoveryRestored': 1}));
    expect(find.text('主机已完成 1 项分辨率恢复'), findsOneWidget);
    await show(tester, status({'displayRecoverySkipped': 1}));
    expect(find.text('已保留主机外部显示更改'), findsOneWidget);
    expect(find.textContaining('主机已完成'), findsNothing);
    await show(tester, status());
    expect(find.byKey(const Key('display-recovery-notice')), findsNothing);
  });
  testWidgets(
    'stopped, new and files-only sessions never show stale recovery',
    (tester) async {
      for (final patch in [
        {'state': 'ended'},
        {'displayRecoveryReceived': false},
        {'filesOnly': true},
      ]) {
        await show(
          tester,
          status({
            'displayRecoveryPending': 8,
            'displayTopologyPending': 3,
            ...patch,
          }),
        );
        expect(find.byKey(const Key('display-recovery-notice')), findsNothing);
      }
      final fresh = ViewerStatus.fromMap({'state': 'streaming'});
      expect(fresh.displayRecoveryReceived, isFalse);
      expect(fresh.displayOccupancyKnown, isFalse);
      expect(fresh.displayRecoveryPending, 0);
    },
  );
  for (final language in [kLanguageChinese, kLanguageEnglish]) {
    testWidgets('narrow $language recovery panel remains readable', (
      tester,
    ) async {
      await tester.runAsync(() async {
        final fontPath =
            '${Platform.environment['WINDIR'] ?? 'C:/Windows'}/Fonts/msyh.ttc';
        final artifacts = File(
          Platform.resolvedExecutable,
        ).parent.parent.parent;
        for (final entry in {
          'RecoveryTest': File(fontPath),
          'MaterialIcons': File(
            '${artifacts.path}/material_fonts/MaterialIcons-Regular.otf',
          ),
        }.entries) {
          if (!await entry.value.exists()) continue;
          final font = FontLoader(entry.key);
          font.addFont(entry.value.readAsBytes().then(ByteData.sublistView));
          await font.load();
        }
      });
      AppLanguage.current.value = language;
      tester.view.physicalSize = const Size(380, 200);
      tester.view.devicePixelRatio = 1;
      addTearDown(tester.view.resetPhysicalSize);
      addTearDown(tester.view.resetDevicePixelRatio);
      final key = GlobalKey();
      await tester.pumpWidget(
        MaterialApp(
          theme: ThemeData(fontFamily: 'RecoveryTest'),
          home: RepaintBoundary(
            key: key,
            child: Scaffold(
              backgroundColor: const Color(0xff101114),
              body: Padding(
                padding: const EdgeInsets.all(12),
                child: DisplayRecoveryNotice(
                  status: status({
                    'displayRecoveryPending': 2,
                    'displayRecoveryError':
                        'Display driver refused restoration; retry after the output is available.',
                    'displayRecoveryRestored': 1,
                    'displayTopologyPending': 1,
                    'displayTopologyError':
                        'The original topology is still unavailable.',
                    'displayTopologyRestored': 2,
                    'displayTopologySkipped': 1,
                  }),
                ),
              ),
            ),
          ),
        ),
      );
      await tester.pumpAndSettle();
      expect(tester.takeException(), isNull);
      if (language == kLanguageEnglish) {
        expect(
          find.text('3 host display restorations are still pending'),
          findsOneWidget,
        );
      }
      final boundary =
          key.currentContext!.findRenderObject()! as RenderRepaintBoundary;
      await tester.runAsync(() async {
        final image = await boundary.toImage();
        final bytes = await image.toByteData(format: ui.ImageByteFormat.png);
        final file = File('../build/display-topology-status-$language.png');
        await file.parent.create(recursive: true);
        await file.writeAsBytes(bytes!.buffer.asUint8List());
        image.dispose();
      });
    });
  }
}
